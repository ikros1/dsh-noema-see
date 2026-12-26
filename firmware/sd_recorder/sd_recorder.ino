/*
 * sd_recorder.ino -- XIAO ESP32S3 Sense：高画质视频 + 麦克风 录到 SD 卡，事后走 WiFi 下载
 *
 * 录像: 相机 1600x1200 JPEG (质量可调) -> SD 卡 /Vxxxx.MJV
 *       记录格式: "MJV1" + 重复{ u32 jpegLen, u32 ptsMs, jpeg数据 }
 * 录音: PDM 麦克风 16kHz/16bit/单声道 -> SD 卡 /Axxxx.MJA
 *       记录格式: "MJA1" + 重复{ u32 pcmLen, u32 ptsMs, pcm数据 }
 * 两个文件的 ptsMs 都以录音开始时刻为 0，主机侧按时间戳合并成 AVI(视频+音轨) + WAV。
 *
 * 串口命令 (USB CDC 921600):
 *   WIFI <ssid>|<pass>     连路由器
 *   REC [秒] [质量]         开始录制 (秒=0 表示手动停; 质量 0-63, 默认 12)
 *   STOP                   停止录制
 *   FILES                  列出录像文件
 *   DEL <名字>             删除文件
 *   SRV [端口]             开 TCP 服务(默认5000): "LIST" / "FILE <名字>"
 *   SERF <名字>            直接走串口把文件吐出来(USB 快 14 倍)
 *   INFO                   状态
 */

#include <WiFi.h>
#include <SPI.h>
#include <SD.h>
#include "esp_camera.h"
#include "driver/i2s.h"
#include "esp_heap_caps.h"

#define FW_VER "sd-recorder/1.0"

// ---------------- 相机引脚 (XIAO ESP32S3 Sense) ----------------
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

// ---------------- SD / 麦克风 ----------------
#define SD_CS_PIN   21
#define SD_SCK      7
#define SD_MISO     8
#define SD_MOSI     9
#define MIC_CLK     42
#define MIC_DATA    41
#define MIC_HZ      16000

#define ACHUNK      4096
#define RING_CHUNKS 24          // 约 3 秒缓冲

static bool g_cam_ok = false;
static bool g_sd_ok  = false;
static bool g_mic_ok = false;

static bool g_rec = false;
static File g_vf, g_af;
static uint32_t g_recStartMs = 0;
static uint32_t g_autoStopMs = 0;
static uint32_t g_frames = 0;
static uint32_t g_vbytes = 0;
static uint32_t g_abytes = 0;
static int      g_quality = 12;

static uint8_t *g_ring = nullptr;
static volatile int g_head = 0, g_tail = 0;
static volatile uint32_t g_audioOverflow = 0;

static WiFiServer *g_srv = nullptr;
static bool g_srvOn = false;

// ---------------------------------------------------------------- 相机
static bool camBegin(int quality) {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer   = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM; c.pin_d1 = Y3_GPIO_NUM; c.pin_d2 = Y4_GPIO_NUM; c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM; c.pin_d5 = Y7_GPIO_NUM; c.pin_d6 = Y8_GPIO_NUM; c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM; c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM; c.pin_href = HREF_GPIO_NUM;
  c.pin_sscb_sda = SIOD_GPIO_NUM; c.pin_sscb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM; c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size   = FRAMESIZE_UXGA;
  c.jpeg_quality = quality;
  c.fb_count     = 2;
  c.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
  c.fb_location  = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;

  if (esp_camera_init(&c) != ESP_OK) return false;

  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    // 暗环境调参: 不要再"越暗越提亮", 否则噪点和色偏爆炸
    s->set_brightness(s, 0);          // 之前 2, 会把脸打爆
    s->set_saturation(s, -1);         // 压彩色噪点(青色噪点主要靠它压)
    s->set_whitebal(s, 1); s->set_awb_gain(s, 1);
    s->set_exposure_ctrl(s, 1);
    s->set_aec2(s, 0);                // 关低照度增强
    s->set_ae_level(s, 0);            // 曝光目标回到中性
    s->set_gain_ctrl(s, 1);
    s->set_gainceiling(s, (gainceiling_t)3);   // 上限 16x (之前 128x -> 噪点地狱)
    s->set_bpc(s, 1); s->set_wpc(s, 1); s->set_lenc(s, 1);
  }
  // AE 收敛
  for (int i = 0; i < 8; i++) { camera_fb_t *fb = esp_camera_fb_get(); if (fb) esp_camera_fb_return(fb); delay(25); }
  g_cam_ok = true;
  return true;
}

// ---------------------------------------------------------------- 麦克风 (PDM)
static bool micBegin() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_PDM);
  cfg.sample_rate = MIC_HZ;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 512;
  if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) return false;
  i2s_pin_config_t p = {};
  p.mck_io_num = I2S_PIN_NO_CHANGE;
  p.bck_io_num = I2S_PIN_NO_CHANGE;
  p.ws_io_num  = MIC_CLK;
  p.data_out_num = I2S_PIN_NO_CHANGE;
  p.data_in_num  = MIC_DATA;
  if (i2s_set_pin(I2S_NUM_0, &p) != ESP_OK) return false;
  i2s_set_pdm_rx_down_sample(I2S_NUM_0, I2S_PDM_DSR_16S);
  i2s_zero_dma_buffer(I2S_NUM_0);
  g_mic_ok = true;
  return true;
}

static void audioTask(void *) {
  uint8_t *tmp = (uint8_t *)heap_caps_malloc(ACHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!tmp) tmp = (uint8_t *)malloc(ACHUNK);
  while (true) {
    size_t got = 0;
    while (got < ACHUNK) {
      size_t n = 0;
      if (i2s_read(I2S_NUM_0, tmp + got, ACHUNK - got, &n, pdMS_TO_TICKS(500)) != ESP_OK || n == 0) break;
      got += n;
    }
    if (got == 0) { delay(10); continue; }
    int next = (g_head + 1) % RING_CHUNKS;
    if (next == g_tail) { g_audioOverflow++; continue; }   // 满则丢, 不阻塞
    memcpy(g_ring + g_head * ACHUNK, tmp, ACHUNK);
    g_head = next;
  }
}

// ---------------------------------------------------------------- 录像
static void writeU32(File &f, uint32_t v) { uint8_t b[4] = { (uint8_t)v, (uint8_t)(v>>8), (uint8_t)(v>>16), (uint8_t)(v>>24) }; f.write(b, 4); }

static int findNextIndex() {
  for (int i = 1; i < 9999; i++) {
    char nv[24]; snprintf(nv, sizeof(nv), "/V%04d.MJV", i);
    if (!SD.exists(nv)) return i;
  }
  return 1;
}

static bool recStart(int quality, uint32_t maxSec) {
  if (!g_sd_ok) { Serial.println("ERR SD 未初始化"); return false; }
  if (g_rec) { Serial.println("ERR 已在录制"); return false; }
  if (g_cam_ok) { esp_camera_deinit(); g_cam_ok = false; delay(80); }
  if (!camBegin(quality)) { Serial.println("ERR 相机 init 失败"); return false; }

  g_quality = quality;
  int idx = findNextIndex();
  char vn[24], an[24];
  snprintf(vn, sizeof(vn), "/V%04d.MJV", idx);
  snprintf(an, sizeof(an), "/A%04d.MJA", idx);
  g_vf = SD.open(vn, FILE_WRITE);
  g_af = SD.open(an, FILE_WRITE);
  if (!g_vf || !g_af) { Serial.println("ERR 建文件失败"); g_vf.close(); g_af.close(); return false; }
  g_vf.write((const uint8_t *)"MJV1", 4);
  g_af.write((const uint8_t *)"MJA1", 4);

  if (!g_ring) g_ring = (uint8_t *)heap_caps_malloc(ACHUNK * RING_CHUNKS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  g_head = g_tail = 0; g_audioOverflow = 0;

  if (!g_mic_ok) micBegin();
  xTaskCreatePinnedToCore(audioTask, "audio", 4096, nullptr, 2, nullptr, 1);

  g_rec = true;
  g_recStartMs = millis();
  g_autoStopMs = (maxSec > 0) ? (g_recStartMs + maxSec * 1000UL) : 0;
  g_frames = 0; g_vbytes = 0; g_abytes = 0;
  Serial.printf("REC START idx=%d quality=%d (video=%s audio=%s)\r\n", idx, quality, vn, an);
  if (maxSec) Serial.printf("REC auto-stop in %u s\r\n", maxSec);
  return true;
}

static void recStop() {
  if (!g_rec) { Serial.println("ERR 没在录制"); return; }
  g_rec = false;
  delay(50);
  g_vf.flush(); g_af.flush(); g_vf.close(); g_af.close();
  uint32_t dur = (millis() - g_recStartMs) / 1000;
  Serial.printf("REC STOP frames=%u vbytes=%u abytes=%u dur=%us vfps=%.2f audio_ovf=%u\r\n",
                g_frames, g_vbytes, g_abytes, dur,
                g_frames / (dur > 0 ? (double)dur : 1.0), g_audioOverflow);
}

static void recStep() {
  if (!g_rec) return;
  if (g_autoStopMs && millis() >= g_autoStopMs) { recStop(); return; }

  // 1) 音频排空
  while (g_tail != g_head) {
    uint32_t pts = millis() - g_recStartMs;
    writeU32(g_af, ACHUNK);
    writeU32(g_af, pts);
    g_af.write(g_ring + g_tail * ACHUNK, ACHUNK);
    g_abytes += ACHUNK;
    g_tail = (g_tail + 1) % RING_CHUNKS;
  }

  // 2) 视频
  camera_fb_t *fb = esp_camera_fb_get();
  if (fb) {
    uint32_t pts = millis() - g_recStartMs;
    writeU32(g_vf, fb->len);
    writeU32(g_vf, pts);
    g_vf.write(fb->buf, fb->len);
    g_vbytes += fb->len;
    g_frames++;
    esp_camera_fb_return(fb);
    if ((g_frames % 30) == 0) { g_vf.flush(); g_af.flush(); }
  }
}

// ---------------------------------------------------------------- 文件 / WiFi
static void listFiles() {
  File root = SD.open("/");
  File f = root.openNextFile();
  Serial.println("FILES:");
  while (f) {
    const char *n = f.name();
    if (strstr(n, ".MJV") || strstr(n, ".MJA")) {
      Serial.printf("  %-16s %10u bytes\r\n", n, (unsigned)f.size());
    }
    f = root.openNextFile();
  }
  uint64_t used = SD.usedBytes(), total = SD.cardSize();
  Serial.printf("SD used=%llu MB / %llu MB\r\n", used / (1024ULL*1024ULL), total / (1024ULL*1024ULL));
}

static void serveClient() {
  if (!g_srvOn || g_rec) return;
  WiFiClient c = g_srv->available();
  if (!c) return;
  c.setTimeout(3);
  String line = c.readStringUntil('\n');
  line.trim();
  if (line == "LIST") {
    File root = SD.open("/");
    File f = root.openNextFile();
    while (f) { const char *n = f.name(); if (strstr(n, ".MJV") || strstr(n, ".MJA")) c.printf("FILE %s %u\r\n", n, (unsigned)f.size()); f = root.openNextFile(); }
    c.print("LIST_END\r\n");
  } else if (line.startsWith("FILE ")) {
    String name = line.substring(5); name.trim();
    if (!name.startsWith("/")) name = "/" + name;
    if (!SD.exists(name)) { c.print("ERR no such file\r\n"); }
    else {
      File f = SD.open(name, FILE_READ);
      uint32_t sz = f.size();
      c.printf("SIZE %u\r\n", sz);
      uint8_t *buf = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!buf) buf = (uint8_t *)malloc(16384);
      if (buf) {
        while (f.available()) {
          size_t r = f.read(buf, 16384);
          if (r == 0) break;
          c.write(buf, r);
        }
        free(buf);
      }
      f.close();
    }
  } else {
    c.print("ERR unknown\r\n");
  }
  c.flush();
  delay(20);
  c.stop();
}

// ---------------------------------------------------------------- 命令
static void printHelp() {
  Serial.println("WIFI <ssid>|<pass> | REC [sec] [quality] | STOP | FILES | DEL <name>");
  Serial.println("SRV [port] | SERF <name> | INFO | HELP");
}

static void sendFileSerial(const String &rawName) {
  String name = rawName; name.trim();
  if (!name.startsWith("/")) name = "/" + name;
  if (!SD.exists(name)) { Serial.println("ERR no such file"); return; }
  File f = SD.open(name, FILE_READ);
  uint32_t sz = f.size();
  Serial.printf("SERF %u\r\n", sz);
  uint8_t buf[4096];
  while (f.available()) {
    size_t r = f.read(buf, sizeof(buf));
    if (r == 0) break;
    Serial.write(buf, r);
  }
  Serial.write((const uint8_t *)"\r\n", 2);
  Serial.flush();
  f.close();
  Serial.println("SERF DONE");
}

static void handleLine(String line) {
  line.trim();
  if (!line.length()) return;
  String up = line; up.toUpperCase();

  if (up == "PING") { Serial.println("PONG " FW_VER); return; }
  if (up == "HELP" || up == "?") { printHelp(); return; }
  if (up == "INFO") {
    Serial.printf("FW=%s cam=%d sd=%d mic=%d rec=%d frames=%u heap=%u psram=%u\r\n",
                  FW_VER, g_cam_ok, g_sd_ok, g_mic_ok, g_rec, g_frames,
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
    Serial.printf("WIFI ssid=%s ip=%s rssi=%d\r\n", WiFi.SSID().c_str(),
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return;
  }
  if (up.startsWith("WIFI ")) {
    String rest = line.substring(5); rest.trim();
    int sep = rest.indexOf('|');
    if (sep < 0) { Serial.println("ERR use: WIFI ssid|pass"); return; }
    String ssid = rest.substring(0, sep), pass = rest.substring(sep + 1);
    ssid.trim(); pass.trim();
    WiFi.mode(WIFI_STA); WiFi.setSleep(false);
    WiFi.begin(ssid.c_str(), pass.c_str());
    Serial.printf("WIFI connecting [%s] ...\r\n", ssid.c_str());
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 25000) { delay(300); Serial.print('.'); }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
      WiFi.setSleep(false);
      Serial.printf("WIFI OK ip=%s rssi=%d ch=%d\r\n", WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
    } else Serial.printf("WIFI FAIL status=%d\r\n", (int)WiFi.status());
    return;
  }
  if (up.startsWith("REC")) {
    uint32_t sec = 0; int q = 12;
    String rest = up.substring(3); rest.trim();
    if (rest.length()) {
      int sp = rest.indexOf(' ');
      if (sp < 0) sec = rest.toInt();
      else { sec = rest.substring(0, sp).toInt(); q = rest.substring(sp + 1).toInt(); }
    }
    if (q <= 0) q = 12; if (q > 63) q = 63;
    recStart(q, sec);
    return;
  }
  if (up == "STOP") { recStop(); return; }
  if (up == "FILES") { listFiles(); return; }
  if (up.startsWith("DEL ")) {
    String name = line.substring(4); name.trim(); if (!name.startsWith("/")) name = "/" + name;
    Serial.printf("DEL %s -> %s\r\n", name.c_str(), SD.remove(name) ? "OK" : "FAIL");
    return;
  }
  if (up.startsWith("SRV")) {
    int port = 5000; if (up.length() > 4) port = up.substring(4).toInt(); if (port <= 0) port = 5000;
    if (g_srv) { delete g_srv; g_srv = nullptr; }
    g_srv = new WiFiServer(port);
    g_srv->begin();
    g_srvOn = true;
    Serial.printf("SRV on %s:%d (LIST / FILE <name>)\r\n", WiFi.localIP().toString().c_str(), port);
    return;
  }
  if (up.startsWith("SERF ")) { sendFileSerial(line.substring(5)); return; }

  Serial.printf("ERR unknown '%s'\r\n", line.c_str());
}

void setup() {
  Serial.begin(921600);
  Serial.setRxBufferSize(4096);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 2000) delay(10);
  delay(100);
  Serial.println();
  Serial.println("==============================================");
  Serial.println(" " FW_VER "  (SD video+audio recorder)");
  Serial.println("==============================================");

  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS_PIN);
  g_sd_ok = SD.begin(SD_CS_PIN, SPI, 20000000);
  Serial.printf("SD: %s", g_sd_ok ? "OK" : "FAIL");
  if (g_sd_ok) Serial.printf("  %llu MB", SD.cardSize() / (1024ULL*1024ULL));
  Serial.println();

  g_cam_ok = camBegin(12);
  Serial.printf("CAMERA: %s\r\n", g_cam_ok ? "OK" : "FAIL");
  Serial.printf("MIC: %s (pending)\r\n", "ready");

  Serial.printf("heap=%u psram=%u\r\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
  printHelp();
  Serial.println("READY");
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') { if (line.length()) { handleLine(line); line = ""; } }
    else if (line.length() < 200) line += c;
  }
  recStep();
  if (!g_rec) serveClient();
  delay(1);
}
