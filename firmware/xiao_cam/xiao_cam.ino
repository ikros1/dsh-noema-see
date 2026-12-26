/*
 * xiao_cam.ino  -- Seeed XIAO ESP32S3 Sense 摄像头固件
 *
 * 功能:
 *  1) USB 串口(CDC)命令行: 直接从电脑抓取 JPEG, 不需要 WiFi / 网络
 *  2) WiFi AP + HTTP: /jpg 单张快照, /stream MJPEG 实时流
 *
 * 串口协议 (行结尾 \r\n, 大小写不敏感):
 *   PING              -> PONG <ver>
 *   INFO              -> 板子/PSRAM/传感器/分辨率/WiFi 状态
 *   CAP               -> "IMG <bytes>\r\n" + <bytes> 字节 JPEG + "\r\n"
 *   FS <n>            -> 设置分辨率 0..(FRAMESIZE_MAX-1), 返回 OK 或 ERR
 *   Q <n>             -> JPEG 质量 0(最好)..63(最差)
 *   WIFI <ssid>|<psk> -> 连接路由器, 返回 "WIFI OK <ip>" 或 "WIFI ERR <reason>"
 *   AP                -> 开启热点 XIAO-CAM-xxxx / 12345678
 *   LED 0|1           -> 板载 LED
 *   HELP              -> 命令列表
 *
 * 编译 (arduino-cli, arduino-esp32 2.0.11):
 *   esp32:esp32:XIAO_ESP32S3:PSRAM=opi,FlashSize=8M,PartitionScheme=default_8MB,USBMode=hwcdc,CDCOnBoot=default
 */

#include "esp_camera.h"
#include "esp_timer.h"
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>

#define FW_VERSION "xiao-cam/1.0"

// ---------------- XIAO ESP32S3 Sense 摄像头引脚 ----------------
#define PWDN_GPIO_NUM    -1
#define RESET_GPIO_NUM   -1
#define XCLK_GPIO_NUM    10
#define SIOD_GPIO_NUM    40
#define SIOC_GPIO_NUM    39
#define Y9_GPIO_NUM      48
#define Y8_GPIO_NUM      11
#define Y7_GPIO_NUM      12
#define Y6_GPIO_NUM      14
#define Y5_GPIO_NUM      16
#define Y4_GPIO_NUM      18
#define Y3_GPIO_NUM      17
#define Y2_GPIO_NUM      15
#define VSYNC_GPIO_NUM   38
#define HREF_GPIO_NUM    47
#define PCLK_GPIO_NUM    13

#define LED_PIN          21          // XIAO 板载 LED, 低电平点亮
#define LED_ON()         digitalWrite(LED_PIN, LOW)
#define LED_OFF()        digitalWrite(LED_PIN, HIGH)

// 与 sensor.h 里 framesize_t 的顺序严格一一对应
static const char *FS_NAMES[] = {
  "96x96",     "160x120",   "176x144",   "240x176",   "240x240",   "320x240",
  "400x296",   "480x320",   "640x480",   "800x600",   "1024x768",  "1280x720",
  "1280x1024", "1600x1200", "1920x1080", "720x1280",  "864x1536",  "2048x1536",
  "2560x1440", "2560x1600", "1080x1920", "2560x1920"
};
static const int FS_COUNT = (int)FRAMESIZE_INVALID;

static framesize_t g_framesize = FRAMESIZE_QVGA;   // 320x240: 串口传输最快最稳
static int         g_quality   = 12;
static int         g_max_fs    = 13;               // 由传感器型号决定 (OV2640 -> UXGA)
static bool        g_cam_ok    = false;
static bool        g_sensor_printed = false;
static WebServer   g_server(80);
static bool        g_http_up   = false;

// ------------------------------------------------------------------
static void blink(int n, int ms) {
  for (int i = 0; i < n; i++) {
    LED_ON();  delay(ms);
    LED_OFF(); delay(ms);
  }
}

static bool cameraStart(framesize_t fs) {
  // 切换分辨率时整块重来: 清空帧队列 & 按尺寸重新选 fb_count
  if (g_cam_ok) {
    esp_camera_deinit();
    g_cam_ok = false;
    delay(80);
  }

  camera_config_t config;
  memset(&config, 0, sizeof(config));

  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;

  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sscb_sda = SIOD_GPIO_NUM;
  config.pin_sscb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;

  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size   = fs;
  config.jpeg_quality = g_quality;

  if (psramFound()) {
    config.fb_location = CAMERA_FB_IN_PSRAM;
    // 双缓冲 + GRAB_WHEN_EMPTY: 让 DVP 采集和 USB 传输重叠。
    // (之前用 fb_count=2 + GRAB_LATEST 在大尺寸下拿不到帧, 换成 WHEN_EMPTY 就没问题)
    config.fb_count  = 2;
    config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  } else {
    config.fb_count    = 1;
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.grab_mode   = CAMERA_GRAB_WHEN_EMPTY;
    if (fs > FRAMESIZE_QVGA) {          // 没有 PSRAM 就只能小尺寸
      fs = FRAMESIZE_QVGA;
      config.frame_size = fs;
    }
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("CAMERA INIT FAILED 0x%04x (fs=%d)\r\n", err, (int)fs);
    return false;
  }
  g_cam_ok    = true;
  g_framesize = fs;

  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    // OV2640 / OV3660 通用的一点点默认调优
    s->set_brightness(s, 2);
    s->set_contrast(s, 0);
    s->set_saturation(s, 0);
    s->set_whitebal(s, 1);
    s->set_awb_gain(s, 1);
    s->set_exposure_ctrl(s, 1);
    s->set_aec2(s, 1);                          // 低照度自动曝光 (OV2640 DSP)
    s->set_ae_level(s, 2);                      // 再往上提一档, 暗屋子别一片黑
    s->set_gain_ctrl(s, 1);
    s->set_gainceiling(s, (gainceiling_t)6);    // GAIN_CEILING_128X
    s->set_lenc(s, 1);
    s->set_bpc(s, 1);
    s->set_wpc(s, 1);
    s->set_framesize(s, fs);
    s->set_quality(s, g_quality);

    // 每个传感器的上限不一样 (按 PID 判定): OV2640 2MP / OV3660 3MP / OV5640 5MP
    uint8_t pid = s->id.PID;
    const char *model = "unknown";
    if (pid == 0x26)      { g_max_fs = (int)FRAMESIZE_UXGA;  model = "OV2640 (2MP)";  }
    else if (pid == 0x36) { g_max_fs = (int)FRAMESIZE_QXGA;  model = "OV3660 (3MP)";  }
    else if (pid == 0x56) { g_max_fs = (int)FRAMESIZE_QSXGA; model = "OV5640 (5MP)";  }
    else if (pid == 0x77) { g_max_fs = (int)FRAMESIZE_VGA;   model = "OV7725 (VGA)";  }
    else                  { g_max_fs = (int)FRAMESIZE_UXGA; }

    if (!g_sensor_printed) {
      g_sensor_printed = true;
      Serial.printf("MODEL: %s  max_fs=%d (%s)\r\n", model, g_max_fs, FS_NAMES[g_max_fs]);
      Serial.printf("SENSOR PID=0x%02x VER=0x%02x MIDH=0x%02x MIDL=0x%02x\r\n",
                    s->id.PID, s->id.VER, s->id.MIDH, s->id.MIDL);
    }
  }

  // 让 AE / AWB 收敛: 丢掉前几帧, 否则第一张图会偏暗 (高分辨率尤其明显)
  for (int i = 0; i < 8; i++) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) esp_camera_fb_return(fb);
    delay(25);
  }
  return true;
}

// 在 ms 毫秒内试着拿到一帧 (用来验证某个分辨率真的能出图)
static bool tryFrameWithin(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) { esp_camera_fb_return(fb); return true; }
    delay(50);
  }
  return false;
}

// ------------------------------------------------------------------
// PCA9685 (I2C 舵机驱动) -- 用 XIAO 的 D4/D5 = GPIO5/GPIO6, 与相机不冲突
// 相机占用: 10,13,14,15,16,17,18,38,39,40,47,48 (XCLK/DVP/SCCB), 不含 5/6
// ------------------------------------------------------------------
#define PCA_ADDR        0x40
#define I2C_SDA_PIN     5      // D4
#define I2C_SCL_PIN     6      // D5

static bool g_pca_ok   = false;
static int  g_wire_sda = -1;
static int  g_wire_scl = -1;

static void ensureWire(int sda, int scl, uint32_t hz) {
  if (g_wire_sda == sda && g_wire_scl == scl) return;
  Wire.begin(sda, scl, hz);
  g_wire_sda = sda;
  g_wire_scl = scl;
  delay(5);
}

static void pcaWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(PCA_ADDR);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

static bool pcaInit(uint16_t hz) {
  ensureWire(I2C_SDA_PIN, I2C_SCL_PIN, 400000);
  Wire.beginTransmission(PCA_ADDR);
  if (Wire.endTransmission() != 0) { g_pca_ok = false; return false; }

  pcaWrite(0x00, 0x10);                                  // MODE1: sleep (才能改 prescale)
  uint8_t prescale = (uint8_t)(25000000.0 / (4096.0 * hz) - 0.5);
  pcaWrite(0xFE, prescale);                              // PRESCALE
  pcaWrite(0x00, 0x20);                                  // 唤醒 (RESTART)
  delay(5);
  pcaWrite(0x00, 0xA0);                                  // AI(自增) + RESTART
  pcaWrite(0xFD, 0x10);                                  // MODE2: totem-pole 输出
  // 全部通道归零
  Wire.beginTransmission(PCA_ADDR);
  Wire.write(0xFA); Wire.write(0); Wire.write(0); Wire.write(0); Wire.write(0x10);
  Wire.endTransmission();
  g_pca_ok = true;
  return true;
}

// deg: 0..180, 脉冲 500..2500us, 50Hz -> 20000us 周期
static void servoSet(uint8_t ch, float deg) {
  if (ch > 15) ch = 15;
  if (deg < 0) deg = 0;
  if (deg > 180) deg = 180;
  if (!g_pca_ok && !pcaInit(50)) return;

  uint16_t us  = (uint16_t)(500.0f + deg * (2000.0f / 180.0f));
  uint16_t off = (uint16_t)(((uint32_t)us * 4096UL) / 20000UL);
  if (off > 4095) off = 4095;

  uint8_t base = (uint8_t)(0x06 + 4 * ch);               // LED0_ON_L
  Wire.beginTransmission(PCA_ADDR);
  Wire.write(base);
  Wire.write((uint8_t)0); Wire.write((uint8_t)0);        // ON  = 0
  Wire.write((uint8_t)(off & 0xFF));                     // OFF_L
  Wire.write((uint8_t)(off >> 8));                       // OFF_H
  Wire.endTransmission();
}

static void cmdI2CScan() {
  ensureWire(I2C_SDA_PIN, I2C_SCL_PIN, 100000);
  Serial.printf("I2C scan on SDA=GPIO%d SCL=GPIO%d:\r\n", I2C_SDA_PIN, I2C_SCL_PIN);
  int n = 0;
  for (uint8_t a = 0x08; a < 0x78; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() != 0) continue;
    n++;
    Serial.printf("  0x%02X ACK", a);
    if (a == PCA_ADDR) Serial.print("  <- PCA9685");
    if (a == 0x70)     Serial.print("  <- PCA9685 ALLCALL");
    Serial.println();
  }
  if (n == 0) Serial.println("  (no device)  -- 检查 SDA/SCL 接线、PCA9685 的 VCC 是否上电");
  Serial.printf("%d device(s)\r\n", n);
  g_pca_ok = false;      // 让下一次 servoSet 重新 init
}
// ------------------------------------------------------------------
// SCCB(其实就是类 I2C)扫描 + 读厂商/PID, 用来独立核实模组到底是 OV2640 还是 OV5640
// ------------------------------------------------------------------
static bool sccbRead8(uint8_t addr, uint8_t reg, uint8_t *val) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(true) != 0) return false;
  delay(1);
  if (Wire.requestFrom((int)addr, 1) != 1) return false;
  *val = (uint8_t)Wire.read();
  return true;
}

static bool sccbRead16(uint8_t addr, uint16_t reg, uint8_t *val) {
  Wire.beginTransmission(addr);
  Wire.write((uint8_t)(reg >> 8));
  Wire.write((uint8_t)(reg & 0xFF));
  if (Wire.endTransmission(true) != 0) return false;
  delay(1);
  if (Wire.requestFrom((int)addr, 1) != 1) return false;
  *val = (uint8_t)Wire.read();
  return true;
}

static void cmdProbe() {
  framesize_t keep = g_framesize;
  if (g_cam_ok) {
    esp_camera_deinit();
    g_cam_ok = false;
    delay(150);
  }

  // Arduino 的 Wire 读 OV 系列 SCCB 寄存器不可靠(返回 0x00),
  // 所以这里以"谁在总线上应答"作为证据, 型号以驱动读到的 id 为准。
  Wire.begin(SIOD_GPIO_NUM, SIOC_GPIO_NUM, 100000);
  delay(20);

  Serial.println("SCCB bus scan (SDA=40 SCL=39):");
  uint8_t addrs[8];
  int found = 0;
  for (uint8_t a = 0x08; a < 0x78; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() != 0) continue;
    if (found < 8) addrs[found] = a;
    found++;
    Serial.printf("  0x%02X ACK", a);
    if (a == 0x30)      Serial.print("   <- OV2640 / OV7670 family (8-bit write addr 0x60)");
    else if (a == 0x3C) Serial.print("   <- OV3660 / OV5640 / GC2145 family (8-bit write addr 0x78)");
    uint8_t pid8 = 0, pid16 = 0;
    bool ok8  = sccbRead8(a, 0x0A, &pid8);
    bool ok16 = sccbRead16(a, 0x300A, &pid16);
    if (ok8)  Serial.printf("  reg0x0A=0x%02X", pid8);
    if (ok16) Serial.printf("  reg0x300A=0x%02X", pid16);
    Serial.println();
  }
  if (found == 0) Serial.println("  nothing ACKed -- camera flex cable not seated?");
  Serial.printf("%d device(s) on the SCCB bus\r\n", found);
  if (found == 1) {
    Serial.println("only one camera on the bus -> it is whatever the driver says below");
  } else {
    Serial.println("more than one device ACKed -- the higher one is usually a second camera");
  }

  Wire.end();
  delay(50);

  // 恢复摄像头 (cameraStart 里会重新打印驱动读到的 PID / MODEL)
  if (!cameraStart(keep)) Serial.println("ERR camera restart failed, send FS to retry");
}

// ------------------------------------------------------------------
static camera_fb_t *grab() {
  if (!g_cam_ok) return nullptr;
  // config.grab_mode = CAMERA_GRAB_LATEST, 所以 fb_get 拿到的已经是最新帧,
  // 不需要再丢一帧 (在 UXGA 这种大尺寸下二次 grab 会卡死)
  return esp_camera_fb_get();
}

static void serialCapture() {
  camera_fb_t *fb = grab();
  if (!fb) { Serial.println("ERR no_frame"); return; }

  LED_ON();
  char hdr[32];
  int n = snprintf(hdr, sizeof(hdr), "IMG %u\r\n", (unsigned)fb->len);
  Serial.write((const uint8_t *)hdr, n);
  Serial.write(fb->buf, fb->len);
  Serial.write((const uint8_t *)"\r\n", 2);
  Serial.flush();
  LED_OFF();

  Serial.printf("OK %u bytes %s %dx%d\r\n", (unsigned)fb->len,
                FS_NAMES[g_framesize], fb->width, fb->height);
  esp_camera_fb_return(fb);
}

// ------------------------------------------------------------------
static void handleRoot() {
  static const char PAGE[] PROGMEM =
    "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>XIAO CAM</title>"
    "<body style='margin:0;background:#111;color:#eee;font-family:sans-serif;text-align:center'>"
    "<h3 style='margin:12px'>XIAO ESP32S3 Sense</h3>"
    "<img src='/stream' style='max-width:100%;height:auto'>"
    "<p><a style='color:#6cf' href='/jpg'>snapshot.jpg</a></p>";
  g_server.send_P(200, "text/html; charset=utf-8", PAGE);
}

static void handleJpg() {
  camera_fb_t *fb = grab();
  if (!fb) { g_server.send(503, "text/plain", "no frame"); return; }
  g_server.sendHeader("Cache-Control", "no-store");
  g_server.setContentLength(fb->len);
  g_server.send(200, "image/jpeg", "");
  WiFiClient c = g_server.client();
  c.write(fb->buf, fb->len);
  esp_camera_fb_return(fb);
}

static void handleStream() {
  WiFiClient c = g_server.client();
  c.print("HTTP/1.1 200 OK\r\n"
          "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
          "Cache-Control: no-store\r\n"
          "Connection: close\r\n\r\n");

  while (c.connected()) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) { delay(50); continue; }
    char hdr[128];
    int n = snprintf(hdr, sizeof(hdr),
                     "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                     (unsigned)fb->len);
    c.write((const uint8_t *)hdr, n);
    c.write(fb->buf, fb->len);
    c.write((const uint8_t *)"\r\n", 2);
    esp_camera_fb_return(fb);
    delay(60);  // ~15fps 上限, 防止把小内存压爆
  }
  c.stop();
}

static void httpStart() {
  if (g_http_up) return;
  g_server.on("/", handleRoot);
  g_server.on("/jpg", handleJpg);
  g_server.on("/stream", handleStream);
  g_server.onNotFound([]() { g_server.send(404, "text/plain", "404"); });
  g_server.begin();
  g_http_up = true;
  Serial.printf("HTTP READY http://%s/\r\n", WiFi.localIP().toString().c_str());
}

// ------------------------------------------------------------------
static void printInfo() {
  Serial.printf("FW        : %s\r\n", FW_VERSION);
  Serial.printf("CHIP      : %s rev%d, %d core(s), %d MHz\r\n",
                ESP.getChipModel(), ESP.getChipRevision(), ESP.getChipCores(),
                getCpuFrequencyMhz());
  Serial.printf("FLASH     : %u MB @ %u MHz\r\n", ESP.getFlashChipSize() / 1048576,
                ESP.getFlashChipSpeed() / 1000000);
  Serial.printf("PSRAM     : %s (%u bytes free)\r\n",
                psramFound() ? "found" : "MISSING", (unsigned)ESP.getFreePsram());
  Serial.printf("HEAP      : %u bytes free\r\n", (unsigned)ESP.getFreeHeap());
  Serial.printf("CAMERA    : %s\r\n", g_cam_ok ? "ok" : "not initialized");
  Serial.printf("FRAMESIZE : %d (%s)  QUALITY: %d\r\n", (int)g_framesize,
                FS_NAMES[g_framesize], g_quality);
  Serial.printf("MAXFS     : %d (%s)\r\n", g_max_fs, FS_NAMES[g_max_fs]);
  Serial.printf("WIFI      : mode=%d ip=%s rssi=%d\r\n", (int)WiFi.getMode(),
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
  Serial.printf("HTTP      : %s\r\n", g_http_up ? "running on :80" : "stopped");
  Serial.printf("UPTIME    : %lu ms\r\n", (unsigned long)millis());
}

static void printHelp() {
  Serial.println("PING | INFO | CAP | FS <0-21> | Q <0-63> | BRIGHT <-2..2> | AE <-2..2> | AEC2 <0|1> | LED 0|1");
  Serial.println("PROBE | I2C | SERVO <ch> <deg> | STREAM <n> | BENCH <n> | SAT <-2..2> | GCEIL <0-6> | AWB <0|1>");
  Serial.println("WIFI <ssid>|<password> | AP | HELP");
}

// WIFI ssid|pass   或   WIFI ssid,pass
static void cmdWifi(const String &arg) {
  String rest = arg;
  rest.trim();
  int sep = rest.indexOf('|');
  if (sep < 0) sep = rest.indexOf(',');
  if (sep < 0) { Serial.println("ERR use: WIFI ssid|password"); return; }

  String ssid = rest.substring(0, sep); ssid.trim();
  String psk  = rest.substring(sep + 1); psk.trim();

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), psk.c_str());
  Serial.printf("WIFI connecting to '%s' ...\r\n", ssid.c_str());

  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(250);
    Serial.print('.');
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("WIFI OK %s\r\n", WiFi.localIP().toString().c_str());
    httpStart();
  } else {
    Serial.printf("WIFI ERR status=%d\r\n", (int)WiFi.status());
  }
}

static void cmdAp() {
  uint8_t mac[6] = {0};
  WiFi.macAddress(mac);
  char ssid[32];
  snprintf(ssid, sizeof(ssid), "XIAO-CAM-%02X%02X", mac[4], mac[5]);

  WiFi.mode(WIFI_AP);
  bool ok = WiFi.softAP(ssid, "12345678");
  if (!ok) { Serial.println("AP ERR"); return; }
  Serial.printf("AP OK ssid=%s pass=12345678 ip=%s\r\n", ssid,
                WiFi.softAPIP().toString().c_str());
  httpStart();
}

// ------------------------------------------------------------------
static void handleLine(String line) {
  line.trim();
  if (line.length() == 0) return;

  String up = line;
  up.toUpperCase();

  if (up == "PING")          { Serial.printf("PONG %s\r\n", FW_VERSION); return; }
  if (up == "INFO")          { printInfo(); return; }
  if (up == "HELP" || up == "?") { printHelp(); return; }
  if (up == "CAP" || up == "C" || up == "SNAP") { serialCapture(); return; }
  if (up == "AP")            { cmdAp(); return; }
  if (up == "I2C" || up == "SCAN") { cmdI2CScan(); return; }
  if (up == "PWMALL ") { }
  if (up.startsWith("SERVO ")) {
    // SERVO <ch> <deg>
    int sp1 = line.indexOf(' ');
    int sp2 = line.indexOf(' ', sp1 + 1);
    if (sp1 < 0 || sp2 < 0) { Serial.println("ERR use: SERVO <ch 0-15> <deg 0-180>"); return; }
    int ch  = line.substring(6, sp2).toInt();
    float d = line.substring(sp2 + 1).toFloat();
    if (!g_pca_ok && !pcaInit(50)) { Serial.println("ERR PCA9685 not found at 0x40 (跑 I2C 扫一下)"); return; }
    servoSet((uint8_t)ch, d);
    Serial.printf("OK servo ch=%d deg=%.0f\r\n", ch, d);
    return;
  }
  if (up.startsWith("SERVOALL ")) {
    float d = up.substring(9).toFloat();
    if (!g_pca_ok && !pcaInit(50)) { Serial.println("ERR PCA9685 not found at 0x40"); return; }
    for (uint8_t c = 0; c < 16; c++) servoSet(c, d);
    Serial.printf("OK servo all=%.0f\r\n", d);
    return;
  }
  if (up == "PROBE" || up == "ID") { cmdProbe(); return; }

  if (up.startsWith("FS ")) {
    int v = up.substring(3).toInt();
    if (v < 0 || v >= FS_COUNT) { Serial.printf("ERR range 0-%d\r\n", FS_COUNT - 1); return; }
    if (v > g_max_fs) {
      Serial.printf("ERR %s not supported by this sensor (max %d = %s)\r\n",
                    FS_NAMES[v], g_max_fs, FS_NAMES[g_max_fs]);
      return;
    }

    if (g_cam_ok && (int)g_framesize == v) {
      Serial.printf("OK framesize=%d (%s) unchanged\r\n", v, FS_NAMES[v]);
      return;
    }

    // 换分辨率必须 deinit + init: 驱动的 DMA 帧缓冲是在 init 时按分辨率分配的,
    // 只调 sensor->set_framesize 会出现"报告 1600x1200 但实际还是旧尺寸"的错图。
    // 代价: 每次 deinit/init 会漏一点 PSRAM, 所以录制脚本每次开工前会复位一次板子。
    framesize_t prev = g_framesize;
    if (!cameraStart((framesize_t)v)) {
      Serial.println("ERR re-init failed, trying to restore");
      cameraStart(prev);
      return;
    }
    // 抓一帧验证; 不行就退回上一个分辨率
    if (!tryFrameWithin(4000)) {
      cameraStart(prev);
      Serial.printf("ERR no frame at %s, reverted to %s\r\n", v ? FS_NAMES[v] : "?", FS_NAMES[(int)g_framesize]);
      return;
    }
    Serial.printf("OK framesize=%d (%s)\r\n", v, FS_NAMES[v]);
    return;
  }

  if (up.startsWith("Q ")) {
    int v = up.substring(2).toInt();
    if (v < 0 || v > 63) { Serial.println("ERR range 0-63"); return; }
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    g_quality = v;
    s->set_quality(s, v);
    Serial.printf("OK quality=%d\r\n", v);
    return;
  }

  if (up.startsWith("LED ")) {
    int v = up.substring(4).toInt();
    if (v) LED_ON(); else LED_OFF();
    Serial.printf("OK led=%d\r\n", v);
    return;
  }

  if (up.startsWith("BRIGHT ")) {
    int v = up.substring(7).toInt();
    if (v < -2 || v > 2) { Serial.println("ERR range -2..2"); return; }
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    s->set_brightness(s, v);
    Serial.printf("OK brightness=%d\r\n", v);
    return;
  }

  if (up.startsWith("AE ")) {
    int v = up.substring(3).toInt();
    if (v < -2 || v > 2) { Serial.println("ERR range -2..2"); return; }
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    s->set_ae_level(s, v);
    Serial.printf("OK ae_level=%d\r\n", v);
    return;
  }

  if (up.startsWith("AEC2 ")) {
    int v = up.substring(5).toInt();
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    s->set_aec2(s, v ? 1 : 0);
    Serial.printf("OK aec2=%d\r\n", v ? 1 : 0);
    return;
  }

  // STREAM <n> : 流水线连续吐 n 帧, 中间不再等主机命令 -> 省掉一问一答的往返
  if (up.startsWith("STREAM ")) {
    int n = up.substring(7).toInt();
    if (n < 1) n = 10;
    if (n > 100000) n = 100000;

    uint32_t t0 = millis();
    Serial.printf("STREAM %d\r\n", n);
    int sent = 0;
    for (int i = 0; i < n; i++) {
      camera_fb_t *fb = NULL;
      for (int g = 0; g < 100 && !fb; g++) { fb = esp_camera_fb_get(); if (!fb) delay(10); }
      if (!fb) { Serial.printf("ERR stream stalled at %d\r\n", i); break; }
      char hdr[32];
      int hn = snprintf(hdr, sizeof(hdr), "IMG %u\r\n", (unsigned)fb->len);
      Serial.write((const uint8_t *)hdr, hn);
      Serial.write(fb->buf, fb->len);
      Serial.write((const uint8_t *)"\r\n", 2);
      esp_camera_fb_return(fb);
      sent++;
    }
    Serial.flush();
    uint32_t dt = millis() - t0;
    if (dt == 0) dt = 1;
    Serial.printf("DONE %d frames in %lu ms -> %.2f fps\r\n", sent, dt, sent * 1000.0 / dt);
    return;
  }
  // BENCH <n> : 只测"采一帧"的速度, 不经过 USB 传输 -> 看 sensor/驱动 的天花板
  if (up.startsWith("BENCH ")) {
    int n = up.substring(6).toInt();
    if (n < 1) n = 10;
    if (n > 200) n = 200;
    uint32_t t0 = millis();
    int ok = 0;
    for (int i = 0; i < n; i++) {
      camera_fb_t *fb = esp_camera_fb_get();
      if (fb) { ok++; esp_camera_fb_return(fb); }
    }
    uint32_t dt = millis() - t0;
    if (dt == 0) dt = 1;
    Serial.printf("BENCH %d/%d frames in %lu ms -> %.2f fps capture-only\r\n",
                  ok, n, dt, ok * 1000.0 / dt);
    return;
  }

  // BULK <bytes> : 纯 USB-CDC 吞吐测试 (发固定数据, 不经摄像头)
  if (up.startsWith("BULK ")) {
    uint32_t total = (uint32_t)up.substring(5).toInt();
    if (total < 1024) total = 1024;
    if (total > 64UL * 1024UL * 1024UL) total = 64UL * 1024UL * 1024UL;

    static uint8_t pattern[8192];
    static bool init = false;
    if (!init) {
      uint32_t x = 0x12345678;
      for (size_t i = 0; i < sizeof(pattern); i++) { x = x * 1664525u + 1013904223u; pattern[i] = (uint8_t)(x >> 24); }
      init = true;
    }

    char hdr[40];
    int hn = snprintf(hdr, sizeof(hdr), "BULK %u\r\n", total);
    Serial.write((const uint8_t *)hdr, hn);

    uint32_t sent = 0;
    uint32_t t0 = millis();
    while (sent < total) {
      uint32_t n = sizeof(pattern);
      if (total - sent < n) n = total - sent;
      Serial.write(pattern, n);
      sent += n;
    }
    Serial.flush();
    uint32_t dt = millis() - t0;
    if (dt == 0) dt = 1;
    Serial.printf("\r\nBULK %u bytes in %lu ms -> %.2f MB/s\r\n",
                  total, dt, (total / 1048576.0) / (dt / 1000.0));
    return;
  }
  // ---- 画质调参: SAT <-2..2> / GCEIL <0-6> / AWB <0|1> / EXP / GAIN / BRIGHT / AE 已有
  if (up.startsWith("SAT ")) {
    int v = up.substring(4).toInt();
    if (v < -2 || v > 2) { Serial.println("ERR range -2..2"); return; }
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    s->set_saturation(s, v);
    Serial.printf("OK saturation=%d\r\n", v);
    return;
  }
  if (up.startsWith("GCEIL ")) {
    int v = up.substring(6).toInt();
    if (v < 0 || v > 6) { Serial.println("ERR range 0..6 (0=2x 1=4x 2=8x 3=16x 4=32x 5=64x 6=128x)"); return; }
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    s->set_gainceiling(s, (gainceiling_t)v);
    Serial.printf("OK gainceiling=%d (x%d)\r\n", v, 1 << (v + 1));
    return;
  }
  if (up.startsWith("AWB ")) {
    int v = up.substring(4).toInt();
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    s->set_whitebal(s, v ? 1 : 0);
    s->set_awb_gain(s, v ? 1 : 0);
    Serial.printf("OK awb=%d\r\n", v ? 1 : 0);
    return;
  }
  // EXP 0 -> 自动曝光; EXP 1..1200 -> 手动曝光值 (越大越亮)
  if (up.startsWith("EXP ")) {
    int v = up.substring(4).toInt();
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    if (v <= 0) { s->set_exposure_ctrl(s, 1); Serial.println("OK exposure=auto"); return; }
    if (v > 1200) { Serial.println("ERR range 1..1200"); return; }
    s->set_exposure_ctrl(s, 0);
    s->set_aec_value(s, v);
    Serial.printf("OK exposure=%d (manual)\r\n", v);
    return;
  }

  // GAIN 0 -> 自动增益; GAIN 1..30 -> 手动增益
  if (up.startsWith("GAIN ")) {
    int v = up.substring(5).toInt();
    sensor_t *s = esp_camera_sensor_get();
    if (!s) { Serial.println("ERR no sensor"); return; }
    if (v <= 0) { s->set_gain_ctrl(s, 1); Serial.println("OK gain=auto"); return; }
    if (v > 30) { Serial.println("ERR range 1..30"); return; }
    s->set_gain_ctrl(s, 0);
    s->set_agc_gain(s, v);
    Serial.printf("OK gain=%d (manual)\r\n", v);
    return;
  }

  if (up.startsWith("WIFI ")) { cmdWifi(line.substring(5)); return; }

  Serial.printf("ERR unknown '%s'\r\n", line.c_str());
}

// ------------------------------------------------------------------
void setup() {
  pinMode(LED_PIN, OUTPUT);
  LED_OFF();

  Serial.begin(921600);
  Serial.setRxBufferSize(2048);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 2000) delay(10);   // 等 USB 主机挂上
  delay(120);

  Serial.println();
  Serial.println("==========================================");
  Serial.printf(" %s  (XIAO ESP32S3 Sense)\r\n", FW_VERSION);
  Serial.println("==========================================");

  g_cam_ok = cameraStart(FRAMESIZE_QVGA);
  if (!g_cam_ok) {
    Serial.println("! camera failed - check the Sense camera board is plugged in");
    blink(6, 120);
  } else {
    Serial.printf("CAM READY framesize=%s quality=%d psram=%s\r\n",
                  FS_NAMES[g_framesize], g_quality, psramFound() ? "yes" : "no");
    // 先抓一帧热身, 顺便验证传感器真的在出图
    if (tryFrameWithin(5000)) {
      camera_fb_t *fb = grab();
      if (fb) {
        Serial.printf("WARMUP OK %dx%d %u bytes\r\n", fb->width, fb->height,
                      (unsigned)fb->len);
        esp_camera_fb_return(fb);
      } else {
        Serial.println("WARMUP OK (frame seen)");
      }
    } else {
      Serial.println("WARMUP FAIL (no frame within 5s)");
    }
    blink(2, 80);
  }

  Serial.println("READY  type HELP for commands, CAP to grab a JPEG");
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (line.length()) { handleLine(line); line = ""; }
    } else if (line.length() < 200) {
      line += c;
    }
  }
  if (g_http_up) g_server.handleClient();
  delay(2);
}
