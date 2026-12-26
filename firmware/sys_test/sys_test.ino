/*
 * sys_test.ino -- XIAO ESP32S3 Sense 三项能力实测: WiFi 吞吐 / SD 卡读写 / PDM 麦克风
 *
 * 串口协议 (USB CDC 921600, 行结尾 \r\n):
 *   WIFI <ssid>|<password>    连路由器, 打印 IP/RSSI/channel
 *   IP                        打印当前连接信息
 *   SRV <port>                开 TCP 吞吐测试服务 (默认 5000)
 *                               客户端发 "DL <n>\n" -> 服务器回 n 字节
 *                               客户端发 "UL <n>\n" -> 客户端发 n 字节, 服务器回 "OK <n>\n"
 *   SD                        自动尝试 SD 卡 CS 引脚并初始化
 *   SD <cs>                   指定 CS 引脚初始化
 *   SDTEST <mb>               写读 N MB 测速 (默认 8)
 *   SDLIST                    列根目录
 *   MIC <sec> [hz] [clk] [dat]  PDM 录音, 打印 RMS/峰值, 再把 PCM 整体发出来
 *                               默认 hz=16000 clk=42 dat=41，录完回 "PCM <bytes>\r\n"+数据+"\r\n"
 *   BENCH                     相机无关的循环延时基准 (可忽略)
 *   HELP
 */

#include <WiFi.h>
#include <WiFiUdp.h>
#include <SPI.h>
#include <SD.h>
#include "driver/i2s.h"
#include "esp_wifi.h"
#include "lwip/tcp.h"
#include "esp_heap_caps.h"

#define FW_VER "sys-test/1.0"

// ---------------------------------------------------------------- WiFi
static bool  g_srv_running = false;
static WiFiServer *g_srv = nullptr;

static void printWiFiInfo() {
  Serial.printf("WIFI STATUS: connected=%d ip=%s rssi=%d ch=%d ssid=%s bssid=%s\r\n",
                (int)(WiFi.status() == WL_CONNECTED),
                WiFi.localIP().toString().c_str(),
                WiFi.RSSI(), WiFi.channel(), WiFi.SSID().c_str(),
                WiFi.BSSIDstr().c_str());
}

static bool cmdWifi(const String &arg) {
  String rest = arg;
  rest.trim();
  int sep = rest.indexOf('|');
  if (sep < 0) { Serial.println("ERR use: WIFI ssid|password"); return false; }
  String ssid = rest.substring(0, sep); ssid.trim();
  String pass = rest.substring(sep + 1); pass.trim();

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);          // 关省电, 吞吐最高
  WiFi.begin(ssid.c_str(), pass.c_str());
  Serial.printf("WIFI connecting to [%s] (pass len=%d) ...\r\n", ssid.c_str(), pass.length());

  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 25000) {
    delay(300);
    Serial.print('.');
  }
  Serial.println();
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("WIFI FAIL status=%d (1=IDLE 2=NO_SSID 3=CONNECTED 4=CONNECT_FAILED 6=WRONG_PASSWORD)\r\n",
                  (int)WiFi.status());
    return false;
  }
  // 关键: 连上之后再关一次省电, 否则 802.11 power-save 会让吞吐掉到几十 KB/s
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  delay(200);
  Serial.printf("WIFI OK connect_ms=%lu\r\n", (unsigned long)(millis() - t0));
  printWiFiInfo();
  return true;
}

static void handleClientOnce() {
  if (!g_srv) return;
  WiFiClient c = g_srv->available();
  if (!c) return;

  c.setTimeout(3);
  String line = c.readStringUntil('\n');
  line.trim();
  if (line.length() == 0) { c.stop(); return; }

  static uint8_t txbuf[8192];
  for (int i = 0; i < (int)sizeof(txbuf); i++) txbuf[i] = (uint8_t)(i * 7 + 13);

  if (line.startsWith("HELLO")) {
    c.print("HELLO " FW_VER "\r\n");
  } else if (line.startsWith("DL ")) {
    uint32_t n = (uint32_t)line.substring(3).toInt();
    if (n == 0) n = 1000000;
    uint32_t sent = 0;
    while (sent < n && c.connected()) {
      uint32_t chunk = n - sent;
      if (chunk > sizeof(txbuf)) chunk = sizeof(txbuf);
      size_t w = c.write(txbuf, chunk);
      if (w == 0) break;
      sent += w;
    }
    c.flush();
    c.print("\r\nDL_DONE " + String(sent) + "\r\n");
  } else if (line.startsWith("UL ")) {
    uint32_t n = (uint32_t)line.substring(3).toInt();
    if (n == 0) n = 1000000;
    uint32_t got = 0;
    uint8_t buf[4096];
    uint32_t lastData = millis();
    while (got < n && c.connected()) {
      int avail = c.available();
      if (avail <= 0) {
        if (millis() - lastData > 5000) break;
        delay(1);
        continue;
      }
      int rd = c.read(buf, (size_t)((avail > (int)sizeof(buf)) ? (int)sizeof(buf) : avail));
      if (rd > 0) { got += rd; lastData = millis(); }
    }
    c.print("UL_DONE " + String(got) + "\r\n");
  } else {
    c.print("ERR unknown cmd\r\n");
  }
  c.flush();
  delay(5);
  c.stop();
}

// ---------------------------------------------------------------- SD
static int g_sd_cs = -1;

static bool sdTryBegin(int cs, uint32_t hz) {
  SPI.begin(7, 8, 9, cs);           // SCK=7 MISO=8 MOSI=9
  if (!SD.begin(cs, SPI, hz)) return false;
  g_sd_cs = cs;
  return true;
}

static bool cmdSd(int csArg) {
  static const int cands[] = { 21, 3, 4, 44, 43, 5, 6 };
  if (csArg >= 0) {
    Serial.printf("SD try CS=GPIO%d ...\r\n", csArg);
    if (sdTryBegin(csArg, 20000000)) { Serial.printf("SD OK cs=GPIO%d\r\n", csArg); return true; }
    Serial.printf("SD FAIL cs=GPIO%d\r\n", csArg);
    return false;
  }
  for (int cs : cands) {
    Serial.printf("SD try CS=GPIO%d ... ", cs);
    if (sdTryBegin(cs, 20000000)) {
      Serial.printf("OK\r\n");
      return true;
    }
    Serial.println("no");
  }
  Serial.println("SD FAIL: 所有候选 CS 都不通 (插卡了? 卡是 FAT32?)");
  return false;
}

static void sdInfo() {
  uint8_t type = SD.cardType();
  const char *t = "UNKNOWN";
  if (type == CARD_MMC) t = "MMC";
  else if (type == CARD_SD) t = "SDSC";
  else if (type == CARD_SDHC) t = "SDHC/SDXC";
  uint64_t mb = SD.cardSize() / (1024ULL * 1024ULL);
  Serial.printf("SD card: type=%s size=%llu MB used=%llu MB cs=GPIO%d\r\n",
                t, mb, (unsigned long long)(SD.usedBytes() / (1024ULL * 1024ULL)), g_sd_cs);
}

static void sdSpeedTest(uint32_t mb) {
  if (g_sd_cs < 0) { Serial.println("ERR SD 未初始化, 先发 SD"); return; }
  if (mb < 1) mb = 8;
  uint32_t total = mb * 1024UL * 1024UL;
  const size_t BLK = 32768;
  uint8_t *blk = (uint8_t *)heap_caps_malloc(BLK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!blk) blk = (uint8_t *)malloc(BLK);
  if (!blk) { Serial.println("ERR 分配缓冲失败"); return; }
  for (size_t i = 0; i < BLK; i++) blk[i] = (uint8_t)(i * 31 + 7);

  File f = SD.open("/sdtest.bin", FILE_WRITE);
  if (!f) { Serial.println("ERR 打不开 /sdtest.bin"); free(blk); return; }

  uint32_t t0 = millis();
  uint32_t written = 0;
  while (written < total) {
    size_t w = f.write(blk, BLK);
    if (w != BLK) break;
    written += BLK;
  }
  f.flush();
  uint32_t dtW = millis() - t0;
  f.close();
  Serial.printf("SD WRITE %u MB in %lu ms -> %.2f MB/s\r\n", written / (1024 * 1024), dtW,
                (written / 1048576.0) / (dtW / 1000.0));

  f = SD.open("/sdtest.bin", FILE_READ);
  if (!f) { Serial.println("ERR 读不回"); free(blk); return; }
  uint32_t t1 = millis();
  uint32_t readBytes = 0;
  int mismatch = 0;
  while (readBytes < total) {
    size_t r = f.read(blk, BLK);
    if (r == 0) break;
    if (blk[0] != (uint8_t)7) mismatch++;
    readBytes += r;
  }
  uint32_t dtR = millis() - t1;
  f.close();
  Serial.printf("SD READ  %u MB in %lu ms -> %.2f MB/s (block mismatch=%d)\r\n",
                readBytes / (1024 * 1024), dtR, (readBytes / 1048576.0) / (dtR / 1000.0), mismatch);

  SD.remove("/sdtest.bin");
  free(blk);
}

static void sdList() {
  File root = SD.open("/");
  if (!root) { Serial.println("ERR 打不开根目录"); return; }
  File f = root.openNextFile();
  int n = 0;
  while (f && n < 20) {
    Serial.printf("  %s  %u bytes\r\n", f.name(), (unsigned)f.size());
    f = root.openNextFile();
    n++;
  }
  Serial.printf("SDLIST done, %d entries\r\n", n);
}

// ---------------------------------------------------------------- Mic (PDM)
static bool g_mic_ok = false;

static bool micBegin(int hz, int clkPin, int dataPin) {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_PDM);
  cfg.sample_rate = hz;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 512;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = false;
  cfg.fixed_mclk = 0;

  if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) {
    Serial.println("ERR i2s_driver_install 失败");
    return false;
  }
  i2s_pin_config_t pins = {};
  pins.mck_io_num   = I2S_PIN_NO_CHANGE;
  pins.bck_io_num   = I2S_PIN_NO_CHANGE;
  pins.ws_io_num    = clkPin;      // PDM CLK 输出
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num  = dataPin;     // PDM DATA 输入
  if (i2s_set_pin(I2S_NUM_0, &pins) != ESP_OK) {
    Serial.println("ERR i2s_set_pin 失败");
    return false;
  }
  i2s_set_pdm_rx_down_sample(I2S_NUM_0, I2S_PDM_DSR_16S);
  i2s_zero_dma_buffer(I2S_NUM_0);
  g_mic_ok = true;
  return true;
}

static void micRecord(float seconds, int hz, int clkPin, int dataPin) {
  if (g_mic_ok) { i2s_driver_uninstall(I2S_NUM_0); g_mic_ok = false; }
  if (!micBegin(hz, clkPin, dataPin)) return;

  uint32_t samples = (uint32_t)(seconds * hz);
  uint32_t bytes   = samples * 2;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t *)malloc(bytes);
  if (!buf) { Serial.println("ERR 分配录音缓冲失败"); return; }

  Serial.printf("MIC recording %.1f s @ %d Hz (clk=GPIO%d dat=GPIO%d) ...\r\n",
                seconds, hz, clkPin, dataPin);

  uint32_t got = 0;
  uint32_t t0 = millis();
  while (got < bytes && millis() - t0 < (uint32_t)(seconds * 1000 + 3000)) {
    size_t n = 0;
    esp_err_t r = i2s_read(I2S_NUM_0, buf + got, bytes - got, &n, pdMS_TO_TICKS(1000));
    if (r == ESP_OK && n > 0) got += n;
  }

  // 统计
  int16_t *s = (int16_t *)buf;
  uint32_t n2 = got / 2;
  double sum = 0, sumsq = 0; int16_t peak = 0;
  for (uint32_t i = 0; i < n2; i++) {
    int16_t v = s[i];
    sum += v; sumsq += (double)v * v;
    if (abs(v) > abs(peak)) peak = v;
  }
  double rms = (n2 > 0) ? sqrt(sumsq / n2) : 0;
  double dc  = (n2 > 0) ? sum / n2 : 0;
  double dbfs = (rms > 0) ? 20.0 * log10(rms / 32768.0) : -999;

  Serial.printf("MIC got=%u bytes (%.2f s) rms=%.1f dc=%.1f peak=%d dbfs=%.1f\r\n",
                got, got / 2.0 / hz, rms, dc, peak, dbfs);

  // 把 PCM 整体发出去 (主机存 WAV)
  Serial.printf("PCM %u\r\n", got);
  size_t off = 0;
  while (off < got) {
    size_t chunk = got - off;
    if (chunk > 4096) chunk = 4096;
    Serial.write(buf + off, chunk);
    off += chunk;
  }
  Serial.write((const uint8_t *)"\r\n", 2);
  Serial.flush();
  Serial.println("MIC DONE");

  i2s_driver_uninstall(I2S_NUM_0);
  g_mic_ok = false;
  free(buf);
}

// ---------------------------------------------------------------- 命令
static void printHelp() {
  Serial.println("WIFI <ssid>|<password> | IP | SRV <port> | SD | SD <cs> | SDTEST <mb> | SDLIST");
  Serial.println("MIC <sec> [hz] [clk] [dat] | UDP <ip> <port> <pkts> [size]");
  Serial.println("APINFO | SCAN | PROTO <bits> | BW <20|40> | INFO | HELP");
}

static void handleLine(String line) {
  line.trim();
  if (!line.length()) return;
  String up = line;
  up.toUpperCase();

  if (up == "PING") { Serial.println("PONG " FW_VER); return; }
  if (up == "HELP" || up == "?") { printHelp(); return; }
  if (up == "IP") { printWiFiInfo(); return; }
  if (up == "INFO") {
    Serial.printf("FW=%s heap=%u psram=%u chip=%s\r\n", FW_VER,
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram(), ESP.getChipModel());
    printWiFiInfo();
    return;
  }
  if (up.startsWith("WIFI ")) { cmdWifi(line.substring(5)); return; }

  // UDP <pc_ip> <port> <packets> [size] : 纯 UDP 灌包, 测射频真实能力 (绕开 TCP 窗口)
  if (up.startsWith("UDP ")) {
    String a = line.substring(4); a.trim();
    int sp1 = a.indexOf(' ');
    int sp2 = a.indexOf(' ', sp1 + 1);
    if (sp1 < 0 || sp2 < 0) { Serial.println("ERR use: UDP <ip> <port> <packets> [size]"); return; }
    String ipStr = a.substring(0, sp1);
    int port = a.substring(sp1 + 1, sp2).toInt();
    String rest = a.substring(sp2 + 1); rest.trim();
    int sp3 = rest.indexOf(' ');
    int pkts = (sp3 < 0) ? rest.toInt() : rest.substring(0, sp3).toInt();
    int sz = (sp3 < 0) ? 1400 : rest.substring(sp3 + 1).toInt();
    if (pkts <= 0) pkts = 1000;
    if (sz <= 0 || sz > 1460) sz = 1400;

    static WiFiUDP udp;
    udp.begin(0);
    IPAddress dst;
    if (!dst.fromString(ipStr)) { Serial.println("ERR ip 格式不对"); return; }

    uint8_t *p = (uint8_t *)malloc(sz);
    for (int i = 0; i < sz; i++) p[i] = (uint8_t)i;
    Serial.printf("UDP blast -> %s:%d %d x %d bytes\r\n", ipStr.c_str(), port, pkts, sz);
    uint32_t t0 = millis();
    int ok = 0;
    for (int i = 0; i < pkts; i++) {
      udp.beginPacket(dst, port);
      udp.write(p, sz);
      if (udp.endPacket()) ok++;
    }
    uint32_t dt = millis() - t0;
    if (dt == 0) dt = 1;
    double bytesSent = (double)ok * sz;
    Serial.printf("UDP sent=%d pkt in %lu ms -> %.2f Mbit/s (%.2f MB/s)\r\n",
                  ok, dt, (bytesSent * 8 / 1e6) / (dt / 1000.0), (bytesSent / 1048576.0) / (dt / 1000.0));
    free(p);
    return;
  }
  if (up == "APINFO") {
    wifi_ap_record_t rec;
    if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
      Serial.printf("APINFO ssid=%s bssid=%02X:%02X:%02X:%02X:%02X:%02X rssi=%d ch=%d sec_ch=%d\r\n",
                    rec.ssid, rec.bssid[0], rec.bssid[1], rec.bssid[2], rec.bssid[3], rec.bssid[4], rec.bssid[5],
                    rec.rssi, rec.primary, rec.second);
      Serial.printf("APINFO phy_11b=%d phy_11g=%d phy_11n=%d phy_lr=%d authmode=%d\r\n",
                    rec.phy_11b, rec.phy_11g, rec.phy_11n, rec.phy_lr, (int)rec.authmode);
    } else {
      Serial.println("APINFO 未连接");
    }
    return;
  }

  if (up == "SCAN") {
    int n = WiFi.scanNetworks(false, true);
    Serial.printf("SCAN %d networks:\r\n", n);
    for (int i = 0; i < n && i < 15; i++) {
      Serial.printf("  %-24s rssi=%4d ch=%2d enc=%d\r\n",
                    WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i), (int)WiFi.encryptionType(i));
    }
    return;
  }

  if (up.startsWith("PROTO ")) {
    uint32_t m = (uint32_t)up.substring(6).toInt();
    esp_err_t r = esp_wifi_set_protocol(WIFI_IF_STA, (uint8_t)m);
    Serial.printf("PROTO bits=%u -> %s (1=11b 2=11g 4=11n 8=lr)\r\n", (unsigned)m, r == ESP_OK ? "OK" : "FAIL");
    return;
  }

  if (up.startsWith("BW ")) {
    int w = up.substring(3).toInt();
    esp_err_t r = esp_wifi_set_bandwidth(WIFI_IF_STA, w == 40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
    Serial.printf("BW %dMHz -> %s\r\n", w, r == ESP_OK ? "OK" : "FAIL");
    return;
  }
  if (up == "PHY") {
    wifi_ps_type_t ps = WIFI_PS_NONE;
    esp_wifi_get_ps(&ps);
    wifi_mode_t m; esp_wifi_get_mode(&m);
    int8_t pwr = 0; esp_wifi_get_max_tx_power(&pwr);
    Serial.printf("PHY mode=%d ps=%d (0=NONE 1=MIN_MODEM 2=MAX_MODEM) txpower=%.1f dBm rssi=%d\r\n",
                  (int)m, (int)ps, pwr / 4.0, WiFi.RSSI());
    Serial.printf("TCP sndbuf=%d rcvbuf=%d  mtu=%d\r\n", TCP_SND_BUF, TCP_WND, TCP_MSS);
    return;
  }

  if (up.startsWith("SRV")) {
    int port = 5000;
    if (up.length() > 4) port = up.substring(4).toInt();
    if (port <= 0) port = 5000;
    if (g_srv) { delete g_srv; g_srv = nullptr; }
    g_srv = new WiFiServer(port);
    g_srv->begin();
    g_srv->setNoDelay(true);
    g_srv_running = true;
    Serial.printf("SRV listening on %s:%d (DL <n> / UL <n>)\r\n",
                  WiFi.localIP().toString().c_str(), port);
    return;
  }

  if (up == "SD") { if (cmdSd(-1)) sdInfo(); return; }
  if (up.startsWith("SD ")) { int cs = up.substring(3).toInt(); if (cmdSd(cs)) sdInfo(); return; }
  if (up.startsWith("SDTEST")) {
    uint32_t mb = 8;
    if (up.length() > 6) mb = (uint32_t)up.substring(6).toInt();
    sdSpeedTest(mb);
    return;
  }
  if (up == "SDLIST") { sdList(); return; }

  if (up.startsWith("MIC")) {
    float sec = 3.0f;
    int hz = 16000, clk = 42, dat = 41;
    // MIC <sec> [hz] [clk] [dat]
    int p[4]; int cnt = 0;
    String rest = up.substring(3); rest.trim();
    int idx = 0;
    while (idx < (int)rest.length() && cnt < 4) {
      int sp = rest.indexOf(' ', idx);
      String tok = (sp < 0) ? rest.substring(idx) : rest.substring(idx, sp);
      tok.trim();
      if (tok.length()) p[cnt++] = tok.toInt();
      if (sp < 0) break;
      idx = sp + 1;
    }
    if (cnt >= 1 && p[0] > 0) sec = p[0];
    if (cnt >= 2) hz  = p[1];
    if (cnt >= 3) clk = p[2];
    if (cnt >= 4) dat = p[3];
    if (sec < 0.5f) sec = 0.5f;
    if (sec > 10.0f) sec = 10.0f;
    micRecord(sec, hz, clk, dat);
    return;
  }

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
  Serial.println(" " FW_VER "  (WiFi / SD / PDM mic self-test)");
  Serial.println("==============================================");
  Serial.printf("heap=%u psram=%u\r\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
  printHelp();
  Serial.println("READY");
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
  if (g_srv_running) handleClientOnce();
  delay(1);
}
