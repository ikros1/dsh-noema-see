/*
 * gimbal_api.ino -- XIAO ESP32S3 Sense 云台相机（极简版 gimbal-api/2.0）
 *
 * 设计原则（2026-11-23 重构）：
 *   1. 轴只有两个名字：pitch(俯仰, PCA9685 ch0) / yaw(水平, ch1)。没有 pan/tilt 别名。
 *   2. 取帧只有一条路：/capture -> 写 SD -> /download 取回。
 *      板端不再"通过 HTTP 直接吐内存里的 JPEG"，所以不存在"这是哪一帧"的问题：
 *      每次 capture 都是**先删旧文件再写新文件**，下载到的必然是最后一次拍摄的结果。
 *   3. 文件名全部写死，临时文件总量固定（覆盖写）；永久文件必须由调用方给名字。
 *
 * SD 布局（根目录两个文件夹）：
 *   /TMP/   固定名，开机清空，覆盖写（总量恒定）
 *             frame.jpg          所有取帧（看一眼/拍照都用它）
 *             scan1..scan9.jpg   九宫格扫描（3x3，位置写死）
 *             video.mjv/.mja     录像（视频 + 音轨）
 *             audio.wav          录音
 *   /PERM/  永久，开机不动，文件名由调用方指定
 *
 * HTTP API：
 *   GET /status
 *   GET /capture?q=high|normal|fast[&save=1&name=]
 *   GET /record?seconds=&q=[&save=1&name=]
 *   GET /audio?seconds=[&save=1&name=]
 *   GET /scan[&save=1&name=]
 *   GET /stop
 *   GET /move?pitch=&yaw=[&speed=&accel=]
 *   GET /golevel
 *   GET /sensor[?preset=auto|lowlight]
 *   GET /files
 *   GET /download?f=/TMP/frame.jpg[&start=&len=]
 *   GET /delete?f=
 *   GET /level?pitch=&yaw= ; GET /save ; GET /config ; GET /wifi ; GET /reboot
 */

#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include "esp_camera.h"
#include "driver/i2s.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_system.h"
#include <Preferences.h>

#define FW_VER "gimbal-api/2.0"

// ---------------------------------------------------------------- 网络
static char g_ssid[33] = "ikaros_home";
static char g_pass[65] = "adgjmptw@ikros";
static const char *AP_SSID = "GIMBAL-CFG";
static const char *AP_PASS = "12345678";

// ---------------------------------------------------------------- 相机引脚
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

// ---------------------------------------------------------------- SD / 麦克风
#define SD_CS_PIN   21
#define SD_SCK      7
#define SD_MISO     8
#define SD_MOSI     9
#define MIC_CLK     42
#define MIC_DATA    41
#define MIC_HZ      16000
#define ACHUNK      4096
#define RING_CHUNKS 96

// ---------------------------------------------------------------- 云台
#define I2C_SDA_PIN 5
#define I2C_SCL_PIN 6
#define PCA_ADDR    0x40
#define CH_PITCH    0
#define CH_YAW      1
#define SERVO_MIN_US 500
#define SERVO_MAX_US 2500

// ---------------------------------------------------------------- SD 布局（写死）
#define DIR_TMP   "/TMP"
#define DIR_PERM  "/PERM"
#define F_FRAME   DIR_TMP "/frame.jpg"
#define F_VIDEO   DIR_TMP "/video.mjv"
#define F_VIDAUD  DIR_TMP "/video.mja"
#define F_AUDIO   DIR_TMP "/audio.wav"
#define SCAN_N    9

static bool g_cam_ok = false, g_sd_ok = false, g_mic_ok = false, g_pca_ok = false;
static int  g_pca_addr = PCA_ADDR;
static int  g_mux_addr = -1;
static int  g_pca_ch = 0xFF;
static bool g_ap_mode = false;

// 这些结构必须定义在**第一个函数之前**：Arduino 会把所有函数原型集中插到文件靠前的位置，
// 原型里用到未定义的结构就会编译失败（踩过一次，FrameInfo 那次就是这么挂的）。
struct AviStats {
  uint32_t frames = 0, vFirst = 0, vLast = 0, vBytes = 0, vMax = 0;
  uint32_t aRecs = 0, aBytes = 0;
  uint32_t moviBytes = 0;
  uint16_t w = 1600, h = 1200;
  bool hasAudio = false;
};
// 基准测试结果（/bench、/sdbench 写入，/status 读出来对照）
static uint32_t g_benchKbs = 0, g_benchMs = 0, g_benchBytes = 0;
static uint32_t g_sdKbs = 0, g_sdMs = 0, g_sdBytes = 0;
static uint32_t g_upKbs = 0, g_upMs = 0, g_upBytes = 0;
static uint32_t g_sndBufBytes = 0;
// 抓包统计（/sniff）：看空口上都在用什么速率、谁在吃时间
static volatile uint32_t g_legacyHist[32];
static volatile uint32_t g_htHist[32];
static volatile int g_sniffRssi = 0;
static volatile uint32_t g_sniffTotal = 0;
static volatile uint32_t g_sniffBytes = 0;
static volatile uint32_t g_sniffMgmt = 0, g_sniffData = 0, g_sniffCtrl = 0;
static uint8_t  g_myMac[6] = {0};
static volatile uint32_t g_toMeHist[32];    // 发给板子的帧，按速率
static volatile uint32_t g_fromMeHist[32];  // 板子发出的帧，按速率
static volatile int g_toMeRssi = 0;   // client.availableForWrite() 的实际值

struct TransJob {
  char vp[48];
  char ap[48];
  char out[48];
};

// ---------------------------------------------------------------- 任务单例
enum JobState : uint8_t { JOB_IDLE, JOB_CAPTURE, JOB_RECORD, JOB_AUDIO, JOB_SCAN, JOB_MOVE, JOB_TRANSCODE, JOB_DONE, JOB_ERROR };
static JobState g_state = JOB_IDLE;
static char     g_msg[72] = "idle";
static uint32_t g_jobStartMs = 0;
static float    g_progress = 0;
static uint32_t g_frames = 0;
static uint32_t g_bytes = 0;

static const char *stateName() {
  switch (g_state) {
    case JOB_CAPTURE: return "capturing";
    case JOB_RECORD:  return "recording";
    case JOB_AUDIO:   return "recording_audio";
    case JOB_SCAN:    return "scanning";
    case JOB_MOVE:    return "moving";
    case JOB_TRANSCODE: return "transcoding";
    case JOB_DONE:    return "done";
    case JOB_ERROR:   return "error";
    default:          return "idle";
  }
}
static bool jobWriting() {
  return g_state == JOB_CAPTURE || g_state == JOB_RECORD || g_state == JOB_AUDIO ||
         g_state == JOB_SCAN || g_state == JOB_TRANSCODE;
}

// ---------------------------------------------------------------- 云台
// 两个轴各有一个独立的速度规划状态：两个舵机在 PCA9685 上是独立通道，
// 可以同时动。对角移动因此只需要 max(轴向时间)，而不是两者相加。
struct Axis {
  bool active = false;
  float startDeg = 90, curDeg = 90, targetDeg = 90;
  float vel = 0, accelCur = 0, maxVel = 60, accel = 150;
  uint32_t lastMs = 0;
};
static Axis g_ax[2];                          // [0]=pitch [1]=yaw
static float g_pose[2] = { 31.0f, 101.2f };   // [0]=pitch [1]=yaw
static inline bool anyMoving() { return g_ax[0].active || g_ax[1].active; }

static float g_capSpeed = 85.0f, g_capAccel = 180.0f, g_capJerk = 600.0f;   // 实测：85°/s 时图质量与 30°/s 无差别
static const float HARD_SPEED = 90.0f, HARD_ACCEL = 180.0f, HARD_JERK = 600.0f;
static float g_pitchMin = 10.0f, g_pitchMax = 170.0f;
static float g_yawMin = 25.0f, g_yawMax = 155.0f;

// ---------------------------------------------------------------- 相机预设（写死）
struct QPreset { const char *name; framesize_t fs; int q; };
static const QPreset QPRESETS[] = {
  { "high",   FRAMESIZE_UXGA, 4  },
  { "normal", FRAMESIZE_UXGA, 10 },
  { "fast",   FRAMESIZE_VGA,  20 },
};
static int g_presetIdx = 1;

// ---------------------------------------------------------------- NVS
static Preferences g_prefs;
static float g_level[2] = { 31.0f, 101.2f };
static bool  g_levelSaved = false;
static int   g_senPreset = 0;
static bool  g_hflip = false, g_vflip = false;
static bool  g_bw40 = false;
static int   g_batPin = -1;
static float g_batRatio = 2.0f;
static uint16_t g_scanRun = 0;

static void loadPrefs() {
  g_prefs.begin("gimbal", false);
  g_level[0] = g_prefs.getFloat("lvl_pitch", 31.0f);
  g_level[1] = g_prefs.getFloat("lvl_yaw", 101.2f);
  g_levelSaved = g_prefs.getBool("level_saved", false);
  g_senPreset = g_prefs.getInt("sen_preset", 0);
  g_hflip = g_prefs.getBool("hflip", false);
  g_vflip = g_prefs.getBool("vflip", false);
  g_bw40 = g_prefs.getBool("bw40", false);
  g_batPin = g_prefs.getInt("bat_pin", -1);
  g_batRatio = g_prefs.getFloat("bat_ratio", 2.0f);
  g_capSpeed = g_prefs.getFloat("cap_speed", g_capSpeed);
  g_capAccel = g_prefs.getFloat("cap_accel", g_capAccel);
  g_capJerk = g_prefs.getFloat("cap_jerk", g_capJerk);
  g_pitchMin = g_prefs.getFloat("pitch_min", g_pitchMin);
  g_pitchMax = g_prefs.getFloat("pitch_max", g_pitchMax);
  g_yawMin = g_prefs.getFloat("yaw_min", g_yawMin);
  g_yawMax = g_prefs.getFloat("yaw_max", g_yawMax);
  g_scanRun = g_prefs.getUShort("scan_run", 0);
  String s = g_prefs.getString("ssid", g_ssid);
  String p = g_prefs.getString("pass", g_pass);
  s.toCharArray(g_ssid, sizeof(g_ssid));
  p.toCharArray(g_pass, sizeof(g_pass));
}

// ---------------------------------------------------------------- I2C / PCA9685
static bool i2cReadReg(uint8_t addr, uint8_t reg, uint8_t *val) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((int)addr, 1) != 1) return false;
  *val = (uint8_t)Wire.read();
  return true;
}
static bool muxSelect(int ch) {
  if (g_mux_addr < 0) return true;
  Wire.beginTransmission(g_mux_addr);
  Wire.write((uint8_t)(1 << ch));
  return Wire.endTransmission() == 0;
}
static void pcaWrite(uint8_t reg, uint8_t val) {
  muxSelect(g_pca_ch < 0 ? 0 : g_pca_ch);
  Wire.beginTransmission(g_pca_addr);
  Wire.write(reg); Wire.write(val);
  Wire.endTransmission();
}
static bool probePca(uint8_t addr, uint8_t *mode1, uint8_t *prescale) {
  Wire.beginTransmission(addr);
  if (Wire.endTransmission() != 0) return false;
  return i2cReadReg(addr, 0x00, mode1) && i2cReadReg(addr, 0xFE, prescale);
}

static void servoWrite(uint8_t ch, float deg) {
  if (deg < 0) deg = 0;
  if (deg > 180) deg = 180;
  uint16_t us = (uint16_t)(SERVO_MIN_US + deg * ((SERVO_MAX_US - SERVO_MIN_US) / 180.0f));
  uint16_t off = (uint16_t)(((uint32_t)us * 4096UL) / 20000UL);
  if (off > 4095) off = 4095;
  muxSelect(g_pca_ch < 0 ? 0 : g_pca_ch);
  Wire.beginTransmission(g_pca_addr);
  Wire.write((uint8_t)(0x06 + 4 * ch));
  Wire.write((uint8_t)0); Wire.write((uint8_t)0);
  Wire.write((uint8_t)(off & 0xFF)); Wire.write((uint8_t)(off >> 8));
  Wire.endTransmission();
  g_pose[ch] = deg;
}

static bool pcaBegin() {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, 400000);
  delay(10);
  for (uint8_t a = 0x40; a < 0x80; a++) {
    if (a == 0x70) continue;
    uint8_t m, p;
    if (!probePca(a, &m, &p)) continue;
    g_pca_addr = a; g_pca_ch = -1;
    break;
  }
  if (g_pca_ch == 0xFF) {
    for (uint8_t mx = 0x70; mx < 0x78 && g_pca_ch == 0xFF; mx++) {
      Wire.beginTransmission(mx);
      if (Wire.endTransmission() != 0) continue;
      g_mux_addr = mx;
      for (int ch = 0; ch < 8 && g_pca_ch == 0xFF; ch++) {
        if (!muxSelect(ch)) continue;
        for (uint8_t a = 0x40; a < 0x80; a++) {
          uint8_t m, p;
          if (!probePca(a, &m, &p)) continue;
          g_pca_addr = a; g_pca_ch = ch;
          break;
        }
      }
      if (g_pca_ch == 0xFF) g_mux_addr = -1;
    }
  }
  if (g_pca_ch == 0xFF) {
    g_pca_ok = false;
    Serial.println("PCA9685: NOT FOUND");
    return false;
  }
  muxSelect(g_pca_ch < 0 ? 0 : g_pca_ch);
  pcaWrite(0x00, 0x10);
  delay(5);
  pcaWrite(0xFE, (uint8_t)(25000000.0 / (4096.0 * 50) - 0.5));
  delay(5);
  for (int ch = 0; ch < 16; ch++) {
    Wire.beginTransmission(g_pca_addr);
    Wire.write((uint8_t)(0x06 + 4 * ch));
    Wire.write((uint8_t)0); Wire.write((uint8_t)0);
    Wire.write((uint8_t)0); Wire.write((uint8_t)0x10);
    Wire.endTransmission();
  }
  servoWrite(CH_PITCH, g_level[0]);
  servoWrite(CH_YAW,   g_level[1]);
  pcaWrite(0xFD, 0x10);
  pcaWrite(0x00, 0xA0);
  delay(10);
  g_pca_ok = true;
  Serial.printf("PCA9685: 0x%02X mux=%d\n", g_pca_addr, g_pca_ch);
  return true;
}

// 单轴启动一个梯形+jerk 限速的运动。两个轴可以同时 active（并行移动）。
static bool axisStart(uint8_t ch, float target, float maxVel, float accel) {
  if (!g_pca_ok) return false;
  float lo = (ch == CH_PITCH) ? g_pitchMin : g_yawMin;
  float hi = (ch == CH_PITCH) ? g_pitchMax : g_yawMax;
  if (target < lo) target = lo;
  if (target > hi) target = hi;
  if (maxVel <= 0) maxVel = g_capSpeed;
  if (maxVel > HARD_SPEED) maxVel = HARD_SPEED;
  if (maxVel > g_capSpeed) maxVel = g_capSpeed;
  if (accel <= 0) accel = g_capAccel;
  if (accel > HARD_ACCEL) accel = HARD_ACCEL;
  if (accel > g_capAccel) accel = g_capAccel;
  Axis &a = g_ax[ch];
  a.active = true;
  a.startDeg = g_pose[ch];
  a.curDeg = g_pose[ch];
  a.targetDeg = target;
  a.maxVel = maxVel;
  a.accel = accel;
  a.vel = 0;
  a.accelCur = 0;
  a.lastMs = millis();
  return true;
}

// 单轴走一拍；返回 true 表示这一轴刚刚到位
static bool axisStep(uint8_t ch) {
  Axis &a = g_ax[ch];
  if (!a.active) return false;
  uint32_t now = millis();
  float dt = (now - a.lastMs) / 1000.0f;
  if (dt < 0.02f) return false;
  a.lastMs = now;
  float remain = a.targetDeg - a.curDeg;
  float dist = fabsf(remain);
  if (dist < 0.4f && fabsf(a.vel) < 3.0f) {
    a.curDeg = a.targetDeg;
    servoWrite(ch, a.curDeg);
    a.active = false;
    a.vel = 0;
    return true;
  }
  float dir = (remain > 0) ? 1.0f : -1.0f;
  float stopDist = (a.vel * a.vel) / (2.0f * fmaxf(a.accel, 5.0f));
  float aWant = (dist <= stopDist) ? (-dir * a.accel) : (dir * a.accel);
  float dA = aWant - a.accelCur;
  float maxDA = g_capJerk * dt;
  if (dA > maxDA) dA = maxDA;
  if (dA < -maxDA) dA = -maxDA;
  a.accelCur += dA;
  a.vel += a.accelCur * dt;
  float vLimit = fminf(a.maxVel, g_capSpeed);
  if (a.vel > vLimit) { a.vel = vLimit; a.accelCur = 0; }
  if (a.vel < -vLimit) { a.vel = -vLimit; a.accelCur = 0; }
  if (dist <= stopDist && ((dir > 0 && a.vel < 0) || (dir < 0 && a.vel > 0))) {
    a.vel = 0; a.accelCur = 0;
  }
  a.curDeg += a.vel * dt;
  if ((dir > 0 && a.curDeg > a.targetDeg) || (dir < 0 && a.curDeg < a.targetDeg)) {
    a.curDeg = a.targetDeg;
    a.vel = 0; a.accelCur = 0;
  }
  servoWrite(ch, a.curDeg);
  return false;
}

static void moveStep() {
  axisStep(CH_PITCH);
  axisStep(CH_YAW);
  // JOB_MOVE 收尾：只要没有轴在动就算到位。
  // （以前还要求"之前动过"，于是 /golevel 在已经处于平视位时永远收不了尾，
  //   /status 会一直报 moving/busy —— 压测收尾时踩到的就是这个。）
  if (g_state == JOB_MOVE && !anyMoving()) {
    g_state = JOB_DONE;
    g_progress = 1;
    snprintf(g_msg, sizeof(g_msg), "at pitch=%.1f yaw=%.1f", g_pose[CH_PITCH], g_pose[CH_YAW]);
  }
}

// 阻塞式：只给开机/回平视这种"必须等到底"的场合用
static void moveBlocking(uint8_t ch, float target) {
  if (!axisStart(ch, target, g_capSpeed, g_capAccel)) return;
  uint32_t t0 = millis();
  while (g_ax[ch].active && millis() - t0 < 20000) { moveStep(); delay(5); }
  delay(250);
}

// ---------------------------------------------------------------- 相机
static void camApplyPreset(int idx) {
  const QPreset &p = QPRESETS[idx];
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  s->set_framesize(s, p.fs);
  s->set_quality(s, p.q);
  if (g_senPreset == 1) {
    s->set_gainceiling(s, (gainceiling_t)6);
    s->set_ae_level(s, 2);
    s->set_denoise(s, 1);
    s->set_brightness(s, 1);
  } else {
    s->set_gainceiling(s, (gainceiling_t)3);
    s->set_ae_level(s, 0);
    s->set_denoise(s, 0);
    s->set_brightness(s, 0);
  }
  s->set_hmirror(s, g_hflip ? 1 : 0);
  s->set_vflip(s, g_vflip ? 1 : 0);
}

static bool camBegin(int presetIdx) {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0; c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM; c.pin_d1 = Y3_GPIO_NUM; c.pin_d2 = Y4_GPIO_NUM; c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM; c.pin_d5 = Y7_GPIO_NUM; c.pin_d6 = Y8_GPIO_NUM; c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM; c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM; c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM; c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM; c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = QPRESETS[presetIdx].fs;
  c.jpeg_quality = QPRESETS[presetIdx].q;
  c.fb_count = 2;
  c.grab_mode = CAMERA_GRAB_LATEST;
  c.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  if (esp_camera_init(&c) != ESP_OK) return false;
  camApplyPreset(presetIdx);
  for (int i = 0; i < 3; i++) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) esp_camera_fb_return(fb);
  }
  g_cam_ok = true;
  g_presetIdx = presetIdx;
  return true;
}

static bool camEnsure(int presetIdx) {
  if (g_cam_ok && g_presetIdx == presetIdx) return true;
  if (g_cam_ok) { esp_camera_deinit(); g_cam_ok = false; delay(40); }
  return camBegin(presetIdx);
}

/*
 * 新鲜帧保证（固件层内建，上层不需要任何参数）：
 *   1) 先把驱动队列里已完成的帧全部丢掉（最多 4 帧）；
 *   2) 再取一帧 —— 这一帧必然是"丢完之后"才采集完成的，即本次请求开始之后的新帧。
 * 拿不到就返回 nullptr，调用方回 503（上层重试即可）。
 */
static camera_fb_t *camFreshFrame() {
  if (!g_cam_ok) return nullptr;
  for (int i = 0; i < 2; i++) {
    camera_fb_t *old = esp_camera_fb_get();
    if (!old) break;
    esp_camera_fb_return(old);
  }
  uint32_t t0 = millis();
  while (millis() - t0 < 4000) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) return fb;
    delay(30);
  }
  return nullptr;
}

// ---------------------------------------------------------------- SD 工具
// 覆盖写：先删后写 —— 临时文件永远只有一份，不会读到旧内容
static File sdOpenFresh(const char *path) {
  if (!g_sd_ok) return File();
  if (SD.exists(path)) SD.remove(path);
  return SD.open(path, FILE_WRITE);
}

static int presetIndexOf(const String &name) {
  for (int i = 0; i < (int)(sizeof(QPRESETS) / sizeof(QPRESETS[0])); i++) {
    if (name.equalsIgnoreCase(QPRESETS[i].name)) return i;
  }
  return -1;
}

// ---------------------------------------------------------------- 录影写卡
#define SLOT_N   20
#define SLOT_SZ  200000
static uint8_t *g_slots = nullptr;
static volatile int g_slotLen[SLOT_N];
static volatile uint32_t g_slotPts[SLOT_N];
static volatile int g_qHead = 0, g_qTail = 0;
static volatile uint32_t g_drops = 0;
static volatile bool g_writerRun = false;
static bool g_writerStarted = false;
static File g_vf, g_af, g_wav;
static uint32_t g_recStartMs = 0, g_autoStopMs = 0;
static uint32_t g_wavSamples = 0;
static bool g_audioOnly = false;
static uint8_t *g_ring = nullptr;
static volatile int g_head = 0, g_tail = 0;

static void writeU32(File &f, uint32_t v) {
  uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
  f.write(b, 4);
}

// 音频时间戳按"已写出的样本数"推算，而不是写盘那一刻的 millis()：
// 写卡忙的时候音频块会积压，用墙钟打戳会让整条音轨整体后移（实测 4 s 录像的时间戳能到 8 s）。
static uint32_t g_audioSamplesOut = 0;

static void writerTaskFn(void *) {
  uint32_t flushCnt = 0;
  while (true) {
    if (!g_writerRun) { vTaskDelay(20 / portTICK_PERIOD_MS); continue; }
    if (g_state == JOB_RECORD && !g_audioOnly) {
      int guard = 0;
      while (g_tail != g_head && guard++ < 8) {
        uint32_t pts = g_audioSamplesOut / (MIC_HZ / 1000);   // 毫秒
        writeU32(g_af, ACHUNK);
        writeU32(g_af, pts);
        g_af.write(g_ring + g_tail * ACHUNK, ACHUNK);
        g_bytes += ACHUNK;
        g_audioSamplesOut += ACHUNK / 2;
        g_tail = (g_tail + 1) % RING_CHUNKS;
      }
    }
    if (g_qTail == g_qHead) { vTaskDelay(2 / portTICK_PERIOD_MS); continue; }
    int i = g_qTail;
    if (g_vf) {
      writeU32(g_vf, (uint32_t)g_slotLen[i]);
      writeU32(g_vf, g_slotPts[i]);
      g_vf.write(g_slots + (size_t)i * SLOT_SZ, g_slotLen[i]);
      g_bytes += g_slotLen[i];
      if ((++flushCnt % 32) == 0) g_vf.flush();
    }
    g_qTail = (i + 1) % SLOT_N;
  }
}

static bool queueFrame(const uint8_t *buf, size_t len, uint32_t pts) {
  if (len > SLOT_SZ) return false;
  int next = (g_qHead + 1) % SLOT_N;
  if (next == g_qTail) { g_drops++; return false; }
  memcpy(g_slots + (size_t)g_qHead * SLOT_SZ, buf, len);
  g_slotLen[g_qHead] = (int)len;
  g_slotPts[g_qHead] = pts;
  g_qHead = next;
  return true;
}

// ---------------------------------------------------------------- 麦克风
static bool micBegin() {
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX | I2S_MODE_PDM);
  cfg.sample_rate = MIC_HZ;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8; cfg.dma_buf_len = 512;
  if (i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL) != ESP_OK) return false;
  i2s_pin_config_t p = {};
  p.mck_io_num = I2S_PIN_NO_CHANGE; p.bck_io_num = I2S_PIN_NO_CHANGE;
  p.ws_io_num = MIC_CLK; p.data_out_num = I2S_PIN_NO_CHANGE; p.data_in_num = MIC_DATA;
  if (i2s_set_pin(I2S_NUM_0, &p) != ESP_OK) return false;
  i2s_set_pdm_rx_down_sample(I2S_NUM_0, I2S_PDM_DSR_16S);
  i2s_zero_dma_buffer(I2S_NUM_0);
  g_mic_ok = true;
  return true;
}

/*
 * 采音任务：**只创建一次**，用 g_audioRun 开关。
 * 以前每次 /record、/audio 都 xTaskCreate 一个新的，而这个任务永远不会退出 ——
 * 每次录像永久泄漏 4 KB 栈 + TCB（实测 24 次录像掉 100 KB heap）。
 * 顺带：不用时让它空转，避免多个任务同时抢 I2S。
 */
static volatile bool g_audioRun = false;
static bool g_audioStarted = false;

static void audioTask(void *) {
  uint8_t *tmp = (uint8_t *)heap_caps_malloc(ACHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!tmp) tmp = (uint8_t *)malloc(ACHUNK);
  size_t fill = 0;                // 块内已攒的字节数（跨多次 read 累积）
  for (;;) {
    if (!g_audioRun) { fill = 0; vTaskDelay(50 / portTICK_PERIOD_MS); continue; }
    // 攒满一整块才入环。以前读到半块也照样写整块（后半是上一块的残留），
    // 录像时写卡任务抢 CPU 导致 i2s_read 频繁超时，音频就被"撑"成两倍长。
    size_t n = 0;
    if (i2s_read(I2S_NUM_0, tmp + fill, ACHUNK - fill, &n, pdMS_TO_TICKS(200)) != ESP_OK) n = 0;
    fill += n;
    if (fill < ACHUNK) { vTaskDelay(1 / portTICK_PERIOD_MS); continue; }
    fill = 0;
    int next = (g_head + 1) % RING_CHUNKS;
    if (next == g_tail) continue;                 // 环满：丢掉这一块
    memcpy(g_ring + g_head * ACHUNK, tmp, ACHUNK);
    g_head = next;
  }
}

static void audioTaskEnsure() {
  if (g_audioStarted) return;
  xTaskCreatePinnedToCore(audioTask, "audio", 4096, nullptr, 2, nullptr, 1);
  g_audioStarted = true;
}

static void wavHeader(File &f, uint32_t dataBytes, uint32_t rate) {
  uint8_t h[44];
  uint32_t chunk = 36 + dataBytes, byteRate = rate * 2, fmt = 16, sub = 1;
  uint16_t ch = 1, ba = 2, bits = 16;
  memcpy(h, "RIFF", 4); memcpy(h + 4, &chunk, 4); memcpy(h + 8, "WAVEfmt ", 8);
  memcpy(h + 16, &fmt, 4); memcpy(h + 20, &sub, 2); memcpy(h + 22, &ch, 2);
  memcpy(h + 24, &rate, 4); memcpy(h + 28, &byteRate, 4); memcpy(h + 32, &ba, 2); memcpy(h + 34, &bits, 2);
  memcpy(h + 36, "data", 4); memcpy(h + 40, &dataBytes, 4);
  f.write(h, 44);
}

// ---------------------------------------------------------------- 拍照
static bool jobCapture(int presetIdx, const char *path, char *err, size_t errLen) {
  if (!g_sd_ok) { snprintf(err, errLen, "sd_not_ready"); return false; }
  if (!camEnsure(presetIdx)) { snprintf(err, errLen, "camera_init_failed"); return false; }
  g_state = JOB_CAPTURE;
  g_frames = 0; g_bytes = 0; g_progress = 0;
  snprintf(g_msg, sizeof(g_msg), "capturing");

  camera_fb_t *fb = camFreshFrame();
  if (!fb) {
    g_state = JOB_DONE;
    snprintf(g_msg, sizeof(g_msg), "no frame");
    snprintf(err, errLen, "no_frame");
    return false;
  }
  File f = sdOpenFresh(path);
  if (!f) {
    esp_camera_fb_return(fb);
    g_state = JOB_ERROR;
    snprintf(err, errLen, "cannot_write");
    return false;
  }
  f.write(fb->buf, fb->len);
  f.flush();
  f.close();
  g_bytes = fb->len;
  g_frames = 1;
  esp_camera_fb_return(fb);
  g_state = JOB_DONE;
  g_progress = 1;
  snprintf(g_msg, sizeof(g_msg), "captured %s", path);
  Serial.printf("CAPTURE %s %u\r\n", path, (unsigned)g_bytes);
  return true;
}

// ---------------------------------------------------------------- 录像
static bool jobRecord(uint32_t seconds, int presetIdx, const char *vpath, const char *apath,
                      char *err, size_t errLen) {
  if (!g_sd_ok) { snprintf(err, errLen, "sd_not_ready"); return false; }
  if (!camEnsure(presetIdx)) { snprintf(err, errLen, "camera_init_failed"); return false; }
  g_vf = sdOpenFresh(vpath);
  g_af = sdOpenFresh(apath);
  if (!g_vf || !g_af) {
    g_vf.close(); g_af.close();
    snprintf(err, errLen, "cannot_write");
    return false;
  }
  g_vf.write((const uint8_t *)"MJV1", 4);
  g_af.write((const uint8_t *)"MJA1", 4);
  if (!g_slots) g_slots = (uint8_t *)heap_caps_malloc((size_t)SLOT_N * SLOT_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_slots) {
    g_vf.close(); g_af.close();
    snprintf(err, errLen, "no_psram");
    return false;
  }
  g_qHead = g_qTail = 0; g_drops = 0;
  g_writerRun = true;
  if (!g_writerStarted) {
    xTaskCreatePinnedToCore(writerTaskFn, "sdwrite", 4096, nullptr, 3, nullptr, 0);
    g_writerStarted = true;
  }
  if (!g_ring) g_ring = (uint8_t *)heap_caps_malloc(ACHUNK * RING_CHUNKS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  g_head = g_tail = 0;
  g_audioSamplesOut = 0;          // 音轨时间戳从这个 0 开始按样本数推
  if (!g_mic_ok) micBegin();
  audioTaskEnsure();
  g_audioRun = true;

  g_state = JOB_RECORD;
  g_jobStartMs = millis();
  g_recStartMs = g_jobStartMs;
  g_autoStopMs = g_jobStartMs + seconds * 1000UL;
  g_frames = 0; g_bytes = 0; g_progress = 0;
  g_audioOnly = false;
  snprintf(g_msg, sizeof(g_msg), "recording %lus", (unsigned long)seconds);
  return true;
}

static void jobStopRecord() {
  if (g_state != JOB_RECORD) return;
  uint32_t t0 = millis();
  while (g_qTail != g_qHead && millis() - t0 < 15000) delay(20);
  g_writerRun = false;
  g_audioRun = false;
  delay(80);
  // 停止采音后把环里剩下的音频补写完（否则结尾最多丢 12 s 的声音）
  if (g_af && g_ring) {
    int guard = 0;
    while (g_tail != g_head && guard++ < RING_CHUNKS) {
      uint32_t pts = g_audioSamplesOut / (MIC_HZ / 1000);
      writeU32(g_af, ACHUNK);
      writeU32(g_af, pts);
      g_af.write(g_ring + g_tail * ACHUNK, ACHUNK);
      g_audioSamplesOut += ACHUNK / 2;
      g_tail = (g_tail + 1) % RING_CHUNKS;
    }
  }
  g_vf.flush(); g_af.flush();
  g_vf.close(); g_af.close();
  g_state = JOB_DONE;
  g_progress = 1;
  snprintf(g_msg, sizeof(g_msg), "video done %u frames", (unsigned)g_frames);
  Serial.printf("REC STOP %u frames %u bytes\r\n", (unsigned)g_frames, (unsigned)g_bytes);
}

static void recordStep() {
  if (g_state != JOB_RECORD) return;
  if (g_autoStopMs && millis() >= g_autoStopMs) { jobStopRecord(); return; }
  camera_fb_t *fb = esp_camera_fb_get();
  if (fb) {
    if (queueFrame(fb->buf, fb->len, millis() - g_recStartMs)) g_frames++;
    esp_camera_fb_return(fb);
    if ((g_frames % 60) == 0) g_af.flush();
  }
  if (g_autoStopMs) {
    float pr = (float)(millis() - g_jobStartMs) / (float)(g_autoStopMs - g_jobStartMs);
    g_progress = pr > 1 ? 1 : pr;
  }
}

// ---------------------------------------------------------------- 录音
static bool jobAudio(uint32_t seconds, const char *path, char *err, size_t errLen) {
  if (!g_sd_ok) { snprintf(err, errLen, "sd_not_ready"); return false; }
  if (!g_mic_ok) { g_mic_ok = micBegin(); if (!g_mic_ok) { snprintf(err, errLen, "mic_init_failed"); return false; } }
  g_wav = sdOpenFresh(path);
  if (!g_wav) { snprintf(err, errLen, "cannot_write"); return false; }
  wavHeader(g_wav, 0, MIC_HZ);
  if (!g_ring) g_ring = (uint8_t *)heap_caps_malloc(ACHUNK * RING_CHUNKS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  g_head = g_tail = 0;
  g_wavSamples = 0;
  g_audioOnly = true;
  audioTaskEnsure();
  g_audioRun = true;
  g_state = JOB_AUDIO;
  g_jobStartMs = millis();
  g_autoStopMs = g_jobStartMs + seconds * 1000UL;
  g_bytes = 0; g_progress = 0;
  snprintf(g_msg, sizeof(g_msg), "recording audio %lus", (unsigned long)seconds);
  return true;
}

static void jobStopAudio() {
  if (g_state != JOB_AUDIO) return;
  uint32_t dataBytes = g_wavSamples * 2;
  g_wav.seek(0);
  wavHeader(g_wav, dataBytes, MIC_HZ);
  g_wav.flush();
  g_wav.close();
  g_audioOnly = false;
  g_audioRun = false;
  g_state = JOB_DONE;
  g_progress = 1;
  g_bytes = dataBytes;
  snprintf(g_msg, sizeof(g_msg), "audio done %.1fs", dataBytes / 2.0 / MIC_HZ);
}

static void audioStep() {
  if (g_state != JOB_AUDIO) return;
  if (g_autoStopMs && millis() >= g_autoStopMs) { jobStopAudio(); return; }
  while (g_tail != g_head) {
    uint8_t *src = g_ring + g_tail * ACHUNK;
    static float hpIn = 0, hpOut = 0;
    const float a = 0.98829f;
    for (int i = 0; i < ACHUNK; i += 2) {
      int16_t x = (int16_t)(src[i] | (src[i + 1] << 8));
      float y = a * (hpOut + x - hpIn);
      hpIn = x; hpOut = y;
      int32_t o = (int32_t)y;
      if (o > 32767) o = 32767; else if (o < -32768) o = -32768;
      src[i] = (uint8_t)(o & 0xFF);
      src[i + 1] = (uint8_t)((o >> 8) & 0xFF);
    }
    g_wav.write(src, ACHUNK);
    g_wavSamples += ACHUNK / 2;
    g_tail = (g_tail + 1) % RING_CHUNKS;
  }
  if (g_autoStopMs) {
    float pr = (float)(millis() - g_jobStartMs) / (float)(g_autoStopMs - g_jobStartMs);
    g_progress = pr > 1 ? 1 : pr;
  }
}

// ---------------------------------------------------------------- 九宫格扫描
/*
 * 3x3 九宫格，位置和文件名都写死：
 *   scan1 (pitchMin,yawMin)   scan2 (pitchMin,yawMid)   scan3 (pitchMin,yawMax)
 *   scan4 (pitchMid,yawMin)   scan5 摆正视角(标定值)     scan6 (pitchMid,yawMax)
 *   scan7 (pitchMax,yawMin)   scan8 (pitchMax,yawMid)   scan9 (pitchMax,yawMax)
 * 即：4 个极限角 + 4 个居中极限角 + 1 张摆正视角。
 */
static const char *SCAN_NAMES[SCAN_N] = {
  DIR_TMP "/scan1.jpg", DIR_TMP "/scan2.jpg", DIR_TMP "/scan3.jpg",
  DIR_TMP "/scan4.jpg", DIR_TMP "/scan5.jpg", DIR_TMP "/scan6.jpg",
  DIR_TMP "/scan7.jpg", DIR_TMP "/scan8.jpg", DIR_TMP "/scan9.jpg",
};
static int  g_scanIdx = 0;
static int  g_scanPhase = 0;
static uint32_t g_scanSettleMs = 0;
static char g_scanPrefix[24] = "";
static bool g_scanToPerm = false;

// 3x3 网格：行 = {pitchMin, 平视pitch, pitchMax}，列 = {yawMin, 平视yaw, yawMax}。
// 文件名 scan1..scan9 按**网格位置**固定（scan5 = 中心 = 摆正视角）；拍摄顺序另算（SCAN_TOUR）。
static void scanPose(int i, float *pitch, float *yaw) {
  float pr[3] = { g_pitchMin, g_level[0], g_pitchMax };
  float yc[3] = { g_yawMin,   g_level[1], g_yawMax };
  int r = i / 3, c = i % 3;
  *pitch = pr[r];
  *yaw = yc[c];
}

/*
 * 拍摄顺序（一趟闭合巡回，从平视出发、最后回到平视）：
 *   4(平视, 不动就拍) -> 5 -> 2 -> 1 -> 0 -> 3 -> 6 -> 7 -> 8 -> 回平视
 * 好处：起始点就在平视；每行/每列内部单向扫过，不做"扫完再摇回去"的往返；
 * 唯一一次大位移（走到 pitchMax）只发生一次，且回程顺路。
 * 与按行正序相比省掉约 2/3 的 yaw 往返。
 */
static const uint8_t SCAN_TOUR[SCAN_N] = { 4, 5, 2, 1, 0, 3, 6, 7, 8 };

static bool jobScanStart(bool toPerm, const char *prefix, char *err, size_t errLen) {
  if (!g_sd_ok) { snprintf(err, errLen, "sd_not_ready"); return false; }
  if (!camEnsure(1)) { snprintf(err, errLen, "camera_init_failed"); return false; }
  if (toPerm) {
    if (!prefix || !prefix[0]) { snprintf(err, errLen, "name_required"); return false; }
    snprintf(g_scanPrefix, sizeof(g_scanPrefix), "%s", prefix);
  }
  g_scanToPerm = toPerm;
  g_scanIdx = 0;
  g_scanPhase = 0;
  g_scanSettleMs = 0;
  g_state = JOB_SCAN;
  g_jobStartMs = millis();
  g_frames = 0; g_bytes = 0; g_progress = 0;
  snprintf(g_msg, sizeof(g_msg), "scan 0/%d", SCAN_N);
  return true;
}

// 两轴并行起步到目标位；已到位返回 false
static bool gotoParallel(float pitch, float yaw) {
  bool moved = false;
  if (fabsf(g_pose[CH_PITCH] - pitch) > 0.5f) moved = axisStart(CH_PITCH, pitch, g_capSpeed, g_capAccel);
  if (fabsf(g_pose[CH_YAW] - yaw) > 0.5f) moved = axisStart(CH_YAW, yaw, g_capSpeed, g_capAccel) || moved;
  return moved;
}

static void scanStep() {
  if (g_state != JOB_SCAN) return;
  if (anyMoving()) return;
  if (g_scanIdx >= SCAN_N) {
    // 收尾回平视必须**非阻塞**（交给状态机逐拍推进）。用 moveBlocking 的话这几秒
    // loop 不处理 HTTP，上层的 /status 轮询会直接超时（实测踩过）。
    if (gotoParallel(g_level[0], g_level[1])) return;
    g_state = JOB_DONE;
    g_progress = 1;
    snprintf(g_msg, sizeof(g_msg), "scan done %d shots, back to level", SCAN_N);
    Serial.println("SCAN done");
    return;
  }
  uint8_t cell = SCAN_TOUR[g_scanIdx];
  float pitch, yaw;
  scanPose(cell, &pitch, &yaw);

  if (g_scanPhase == 0) {
    if (gotoParallel(pitch, yaw)) {
      g_scanPhase = 2;          // 正在移动
      g_scanSettleMs = 0;
      return;
    }
    g_scanPhase = 1;            // 已经在位（第一格通常就是平视）
    g_scanSettleMs = millis();
    return;
  }
  if (g_scanPhase == 2) {       // 等两轴都停
    if (anyMoving()) return;
    g_scanPhase = 1;
    g_scanSettleMs = millis();
    return;
  }
  // 停稳后再等一小段：舵机机械上还在走最后 1~2°，等它定住图才不虚
  if (millis() - g_scanSettleMs < 350) return;   // 舵机高速到位后还有余振，等它定住图才不虚

  char path[64];
  if (g_scanToPerm) snprintf(path, sizeof(path), "%s/%s_%d.jpg", DIR_PERM, g_scanPrefix, cell + 1);
  else snprintf(path, sizeof(path), "%s", SCAN_NAMES[cell]);

  camera_fb_t *fb = camFreshFrame();
  if (fb) {
    File f = sdOpenFresh(path);
    if (f) { f.write(fb->buf, fb->len); f.flush(); f.close(); g_bytes += fb->len; g_frames++; }
    esp_camera_fb_return(fb);
  }
  g_scanIdx++;
  g_progress = (float)g_scanIdx / SCAN_N;
  snprintf(g_msg, sizeof(g_msg), "scan %d/%d pitch=%.0f yaw=%.0f", g_scanIdx, SCAN_N, pitch, yaw);
  g_scanPhase = 0;
}

// ---------------------------------------------------------------- AVI 封装（板端转码）
// .mjv/.mja -> AVI(MJPEG + PCM)。全程流式：只按 16 KB 缓冲搬运，
// 不需要把整段录像读进内存（40 MB 的片子 PSRAM 也放不下）。
// AVI 头部需要的所有尺寸都能由"输入记录长度之和"算出来，所以头部一次写完、不用回填。
//
// 为什么在板子上做而不是在 PC 上做：录完直接用手机/浏览器就能看，不用先传 40 MB 再转。
#define AVI_IDX_TMP DIR_TMP "/_idx.tmp"

static uint32_t recPts(File &f, uint32_t *len) {
  uint8_t h[8];
  if (f.read(h, 8) != 8) return 0xFFFFFFFF;
  *len = (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);
  return (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
}

// 从 JPEG 的 SOF 段读宽高（不解码）
static bool jpegDims(File &f, uint32_t len, uint32_t recPos, uint16_t *w, uint16_t *h) {
  uint8_t buf[1024];
  size_t want = len < sizeof(buf) ? len : sizeof(buf);
  size_t n = f.read(buf, want);
  bool ok = false;
  if (n > 16) {
    uint32_t i = 2;
    while (i + 9 < n) {
      if (buf[i] != 0xFF) { i++; continue; }
      uint8_t m = buf[i + 1];
      if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
        *h = (uint16_t)((buf[i + 5] << 8) | buf[i + 6]);
        *w = (uint16_t)((buf[i + 7] << 8) | buf[i + 8]);
        ok = true;
        break;
      }
      uint16_t seg = (uint16_t)((buf[i + 2] << 8) | buf[i + 3]);
      if (seg < 2) break;
      i += 2 + seg;
    }
  }
  f.seek(recPos + len, SeekSet);
  return ok;
}

// 第一遍：只扫记录头，拿到帧数、时长、尺寸、总字节数
static bool aviScan(AviStats &st, const char *vpath, const char *apath) {
  File v = SD.open(vpath, FILE_READ);
  if (!v) return false;
  uint8_t m[4];
  if (v.read(m, 4) != 4 || memcmp(m, "MJV1", 4) != 0) { v.close(); return false; }
  uint32_t len, pts, recStart;
  bool first = true;
  for (;;) {
    recStart = v.position();
    pts = recPts(v, &len);
    if (pts == 0xFFFFFFFF) break;
    if (len == 0 || len > 1000000) break;
    if (first) {
      st.vFirst = pts;
      jpegDims(v, len, recStart + 8, &st.w, &st.h);
      first = false;
    } else {
      v.seek(recStart + 8 + len, SeekSet);
    }
    st.vLast = pts;
    st.frames++;
    st.vBytes += len;
    st.moviBytes += 8 + len + (len & 1);
    if (len > st.vMax) st.vMax = len;
  }
  v.close();
  if (!st.frames) return false;

  if (apath && apath[0]) {
    File a = SD.open(apath, FILE_READ);
    if (a) {
      if (a.read(m, 4) == 4 && memcmp(m, "MJA1", 4) == 0) {
        for (;;) {
          recStart = a.position();
          pts = recPts(a, &len);
          if (pts == 0xFFFFFFFF || len == 0) break;
          a.seek(recStart + 8 + len, SeekSet);
          st.aRecs++;
          st.aBytes += len;
          st.moviBytes += 8 + len + (len & 1);
        }
        st.hasAudio = st.aRecs > 0;
      }
      a.close();
    }
  }
  return true;
}

static uint32_t aviHdrlLen(bool withAudio) {
  uint32_t strlV = 12 + (8 + 56) + (8 + 40);
  uint32_t strlA = withAudio ? (12 + (8 + 56) + (8 + 16)) : 0;
  return 12 + (8 + 56) + strlV + strlA;
}

static void putU16(uint8_t *d, uint16_t v) { d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); }
static void putU32(uint8_t *d, uint32_t v) { d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); d[2] = (uint8_t)(v >> 16); d[3] = (uint8_t)(v >> 24); }
static void putI16(uint8_t *d, int16_t v) { putU16(d, (uint16_t)v); }

static void aviWriteHeader(File &out, const AviStats &st, float fps) {
  const uint32_t SR = 16000, CH = 1, BITS = 16, BLOCK = CH * BITS / 8;
  uint32_t hdrlLen = aviHdrlLen(st.hasAudio);
  uint32_t moviLen = 12 + st.moviBytes;
  uint32_t idxLen = 8 + 16 * (st.frames + st.aRecs);
  uint32_t riffSize = 4 + hdrlLen + moviLen + idxLen;

  uint8_t b[12];
  memcpy(b, "RIFF", 4); putU32(b + 4, riffSize); memcpy(b + 8, "AVI ", 4);
  out.write(b, 12);

  memcpy(b, "LIST", 4); putU32(b + 4, hdrlLen - 8); memcpy(b + 8, "hdrl", 4);
  out.write(b, 12);

  // avih
  uint8_t avih[56];
  memset(avih, 0, sizeof(avih));
  putU32(avih + 0, (uint32_t)(1000000.0f / (fps > 0.1f ? fps : 10.0f)));
  putU32(avih + 4, st.vMax * (uint32_t)(fps > 0.1f ? fps : 10.0f));
  putU32(avih + 12, 0x10);                       // AVIF_HASINDEX
  putU32(avih + 16, st.frames);
  putU32(avih + 24, st.hasAudio ? 2 : 1);        // streams
  putU32(avih + 28, st.vMax);                    // suggested buffer
  putU32(avih + 32, st.w);
  putU32(avih + 36, st.h);
  memcpy(b, "avih", 4); putU32(b + 4, 56); out.write(b, 8); out.write(avih, 56);

  // strl: video
  memcpy(b, "LIST", 4); putU32(b + 4, 4 + (8 + 56) + (8 + 40)); memcpy(b + 8, "strl", 4);
  out.write(b, 12);
  uint8_t strh[56];
  memset(strh, 0, sizeof(strh));
  memcpy(strh, "vids", 4); memcpy(strh + 4, "MJPG", 4);
  putU32(strh + 20, 1000);                                      // scale
  putU32(strh + 24, (uint32_t)((fps > 0.1f ? fps : 10.0f) * 1000.0f));  // rate
  putU32(strh + 32, st.frames);                                 // length
  putU32(strh + 36, st.vMax);
  putU32(strh + 40, 0xFFFFFFFF);                                // quality
  putI16(strh + 52, (int16_t)st.w); putI16(strh + 54, (int16_t)st.h);
  memcpy(b, "strh", 4); putU32(b + 4, 56); out.write(b, 8); out.write(strh, 56);
  uint8_t strf[40];
  memset(strf, 0, sizeof(strf));
  putU32(strf + 0, 40); putU32(strf + 4, st.w); putU32(strf + 8, st.h);
  putU16(strf + 12, 1); putU16(strf + 14, 24);
  memcpy(strf + 16, "MJPG", 4);
  putU32(strf + 20, (uint32_t)st.w * st.h * 3);
  memcpy(b, "strf", 4); putU32(b + 4, 40); out.write(b, 8); out.write(strf, 40);

  if (st.hasAudio) {
    memcpy(b, "LIST", 4); putU32(b + 4, 4 + (8 + 56) + (8 + 16)); memcpy(b + 8, "strl", 4);
    out.write(b, 12);
    memset(strh, 0, sizeof(strh));
    memcpy(strh, "auds", 4); putU32(strh + 4, 1);
    putU32(strh + 20, BLOCK);                                   // scale = block align
    putU32(strh + 24, SR * BLOCK);                              // rate
    putU32(strh + 32, st.aBytes / BLOCK);                       // length = 样本数
    putU32(strh + 36, 4096);
    putU32(strh + 40, 0xFFFFFFFF);
    putU32(strh + 44, BLOCK);                                   // sample size
    memcpy(b, "strh", 4); putU32(b + 4, 56); out.write(b, 8); out.write(strh, 56);
    uint8_t wfx[16];
    memset(wfx, 0, sizeof(wfx));
    putU16(wfx + 0, 1); putU16(wfx + 2, CH);
    putU32(wfx + 4, SR); putU32(wfx + 8, SR * BLOCK);
    putU16(wfx + 12, BLOCK); putU16(wfx + 14, BITS);
    memcpy(b, "strf", 4); putU32(b + 4, 16); out.write(b, 8); out.write(wfx, 16);
  }

  // movi 头
  memcpy(b, "LIST", 4); putU32(b + 4, moviLen - 8); memcpy(b + 8, "movi", 4);
  out.write(b, 12);
}

// 把 src 当前位置的 len 字节搬到 out，并往 idx 写一条索引
static bool copyChunk(File &out, File &idx, const char *tag, File &src, uint32_t len, uint32_t offset,
                      uint8_t *buf, size_t bufLen, uint32_t *done) {
  uint8_t h[8];
  memcpy(h, tag, 4); putU32(h + 4, len);
  if (out.write(h, 8) != 8) return false;
  uint32_t left = len;
  while (left) {
    size_t want = left > bufLen ? bufLen : left;
    size_t n = src.read(buf, want);
    if (n == 0) return false;
    if (out.write(buf, n) != n) return false;
    left -= n;
    *done += n;
  }
  if (len & 1) { uint8_t z = 0; out.write(&z, 1); }
  uint8_t e[16];
  memcpy(e, tag, 4); putU32(e + 4, 0x10); putU32(e + 8, offset); putU32(e + 12, len);
  return idx.write(e, 16) == 16;
}

static void transcodeTaskFn(void *arg) {
  TransJob *j = (TransJob *)arg;
  AviStats st;
  g_frames = 0; g_bytes = 0; g_progress = 0;
  snprintf(g_msg, sizeof(g_msg), "scanning %s", j->vp);

  if (!aviScan(st, j->vp, j->ap)) {
    snprintf(g_msg, sizeof(g_msg), "not a valid MJV: %s", j->vp);
    g_state = JOB_ERROR;
    free(j);
    vTaskDelete(nullptr);
    return;
  }
  uint32_t total = st.vBytes + st.aBytes;
  uint32_t durMs = (st.vLast > st.vFirst) ? (st.vLast - st.vFirst) : 1;
  float fps = st.frames > 1 ? (st.frames * 1000.0f / durMs) : 10.0f;
  Serial.printf("TRANSCODE %s: %u frames %ux%u %.2ffps audio=%u recs\n",
                j->vp, (unsigned)st.frames, st.w, st.h, fps, (unsigned)st.aRecs);
  snprintf(g_msg, sizeof(g_msg), "transcoding %u frames", (unsigned)st.frames);

  uint8_t *buf = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t *)malloc(16384);
  File v = SD.open(j->vp, FILE_READ);
  File a = st.hasAudio ? SD.open(j->ap, FILE_READ) : File();
  File out = sdOpenFresh(j->out);
  File idx = sdOpenFresh(AVI_IDX_TMP);
  bool ok = buf && v && out && idx;
  if (ok) {
    v.seek(4);
    if (st.hasAudio) a.seek(4);
    aviWriteHeader(out, st, fps);

    uint32_t done = 0, off = 4;   // 索引偏移相对 'movi' 四个字符码
    uint32_t vLen = 0, aLen = 0, vPts = 0, aPts = 0, rs;
    bool hasV = false, hasA = false;
    rs = v.position();
    vPts = recPts(v, &vLen); hasV = vPts != 0xFFFFFFFF && vLen > 0;
    if (hasV) v.seek(rs + 8, SeekSet);
    if (st.hasAudio) {
      rs = a.position();
      aPts = recPts(a, &aLen); hasA = aPts != 0xFFFFFFFF && aLen > 0;
      if (hasA) a.seek(rs + 8, SeekSet);
    }
    while (hasV || hasA) {
      bool takeV = hasV && (!hasA || vPts <= aPts);
      if (takeV) {
        if (!copyChunk(out, idx, "00dc", v, vLen, off, buf, 16384, &done)) { ok = false; break; }
        off += 8 + vLen + (vLen & 1);
        g_frames++;
        rs = v.position();
        vPts = recPts(v, &vLen); hasV = vPts != 0xFFFFFFFF && vLen > 0;
        if (hasV) v.seek(rs + 8, SeekSet);
      } else {
        if (!copyChunk(out, idx, "01wb", a, aLen, off, buf, 16384, &done)) { ok = false; break; }
        off += 8 + aLen + (aLen & 1);
        rs = a.position();
        aPts = recPts(a, &aLen); hasA = aPts != 0xFFFFFFFF && aLen > 0;
        if (hasA) a.seek(rs + 8, SeekSet);
      }
      g_bytes = done;
      g_progress = total ? (float)done / (float)total : 0;
      if ((g_frames % 8) == 0) vTaskDelay(1);      // 让出 CPU，HTTP 不卡
    }
    out.flush();
  }

  // 追加 idx1（从临时文件抄过去）
  if (ok) {
    idx.flush(); idx.close();
    File rd = SD.open(AVI_IDX_TMP, FILE_READ);
    if (rd) {
      uint32_t n = rd.size();
      uint8_t h[8];
      memcpy(h, "idx1", 4); putU32(h + 4, n);
      out.write(h, 8);
      uint32_t left = n;
      while (left) {
        size_t want = left > 16384 ? 16384 : left;
        size_t got = rd.read(buf, want);
        if (got == 0) break;
        out.write(buf, got);
        left -= got;
      }
      rd.close();
      out.flush();
    } else {
      ok = false;
    }
  }

  v.close();
  if (a) a.close();
  if (out) out.close();
  if (idx) idx.close();
  SD.remove(AVI_IDX_TMP);
  if (buf) free(buf);

  if (ok) {
    File chk = SD.open(j->out, FILE_READ);
    uint32_t sz = chk ? chk.size() : 0;
    chk.close();
    g_bytes = sz;
    g_progress = 1;
    snprintf(g_msg, sizeof(g_msg), "avi ready %u frames %u KB", (unsigned)st.frames, (unsigned)(sz / 1024));
    Serial.printf("TRANSCODE done %s %u bytes\r\n", j->out, (unsigned)sz);
    g_state = JOB_DONE;
  } else {
    snprintf(g_msg, sizeof(g_msg), "transcode failed");
    g_state = JOB_ERROR;
  }
  free(j);
  vTaskDelete(nullptr);
}

// ---------------------------------------------------------------- /status
static String jsonStatus() {
  String j = "{";
  j += "\"fw\":\"" FW_VER "\",";
  j += "\"state\":\"" + String(stateName()) + "\",";
  j += "\"busy\":" + String((jobWriting() || g_state == JOB_MOVE) ? "true" : "false") + ",";
  j += "\"msg\":\"" + String(g_msg) + "\",";
  j += "\"progress\":" + String(g_progress, 2) + ",";
  j += "\"frames\":" + String(g_frames) + ",\"bytes\":" + String(g_bytes) + ",";
  j += "\"gimbal\":{\"pitch\":" + String(g_pose[CH_PITCH], 1) + ",\"yaw\":" + String(g_pose[CH_YAW], 1) +
       ",\"moving\":" + String(anyMoving() ? "true" : "false") + "},";
  j += "\"limits\":{\"pitch\":[" + String(g_pitchMin, 0) + "," + String(g_pitchMax, 0) + "]," +
       "\"yaw\":[" + String(g_yawMin, 0) + "," + String(g_yawMax, 0) + "]},";
  j += "\"preset\":\"" + String(QPRESETS[g_presetIdx].name) + "\",";
  j += "\"sensor\":\"" + String(g_senPreset == 1 ? "lowlight" : "auto") + "\",";
  j += "\"level\":{\"pitch\":" + String(g_level[0], 1) + ",\"yaw\":" + String(g_level[1], 1) +
       ",\"saved\":" + String(g_levelSaved ? "true" : "false") + "},";
  j += "\"hw\":{\"cam\":" + String(g_cam_ok ? "true" : "false") + ",\"sd\":" + String(g_sd_ok ? "true" : "false") +
       ",\"mic\":" + String(g_mic_ok ? "true" : "false") + ",\"pca\":" + String(g_pca_ok ? "true" : "false") + "},";
  j += "\"battery_v\":";
  if (g_batPin >= 0) j += String(analogReadMilliVolts(g_batPin) * g_batRatio / 1000.0, 2);
  else j += "null";
  j += ",\"writing\":" + String(jobWriting() ? "true" : "false") + ",";
  j += "\"ip\":\"" + WiFi.localIP().toString() + "\",\"rssi\":" + String(WiFi.RSSI()) + ",";
  j += "\"heap\":" + String((unsigned)ESP.getFreeHeap()) + ",";
  j += "\"uptime_ms\":" + String(millis()) + "}";
  return j;
}

// ---------------------------------------------------------------- HTTP
static WebServer server(80);

static void sendJson(const String &body, int code) {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(code, "application/json", body);
}
static void sendErr(int code, const char *err, const char *msg = "") {
  String j = "{\"ok\":false,\"err\":\"" + String(err) + "\"";
  if (msg && msg[0]) j += ",\"msg\":\"" + String(msg) + "\"";
  j += "}";
  sendJson(j, code);
}
static void sendOkExtra(const String &extra) {
  String j = "{\"ok\":true";
  if (extra.length()) j += "," + extra;
  j += ",\"status\":" + jsonStatus() + "}";
  sendJson(j, 200);
}

static bool simpleName(const String &n) {
  return n.length() > 0 && n.length() <= 40 && n.indexOf("..") < 0 && n.indexOf('/') < 0;
}

static void handleStatus() { sendJson(jsonStatus(), 200); }

// GET /capture?q=high|normal|fast[&save=1&name=]
static void handleCapture() {
  if (jobWriting()) { sendErr(409, "busy", "another job is running"); return; }
  int pi = 1;
  if (server.hasArg("q")) {
    pi = presetIndexOf(server.arg("q"));
    if (pi < 0) { sendErr(400, "bad_q", "q must be high|normal|fast"); return; }
  }
  bool save = server.hasArg("save") && (server.arg("save") == "1" || server.arg("save").equalsIgnoreCase("true"));
  char path[64];
  if (save) {
    if (!server.hasArg("name") || !simpleName(server.arg("name"))) { sendErr(400, "name_required", "save=1 requires name="); return; }
    if (g_sd_ok && !SD.exists(DIR_PERM)) SD.mkdir(DIR_PERM);
    snprintf(path, sizeof(path), "%s/%s.jpg", DIR_PERM, server.arg("name").c_str());
  } else {
    snprintf(path, sizeof(path), "%s", F_FRAME);
  }
  char err[32] = "";
  if (!jobCapture(pi, path, err, sizeof(err))) {
    sendErr(strcmp(err, "no_frame") == 0 ? 503 : 500, err, "retry after a moment");
    return;
  }
  String extra = "\"file\":\"" + String(path) + "\",\"bytes\":" + String(g_bytes) +
                 ",\"pitch\":" + String(g_pose[CH_PITCH], 1) + ",\"yaw\":" + String(g_pose[CH_YAW], 1) +
                 ",\"preset\":\"" + String(QPRESETS[pi].name) + "\"";
  sendOkExtra(extra);
}

// GET /record?seconds=&q=[&save=1&name=]
static void handleRecord() {
  if (jobWriting()) { sendErr(409, "busy", "another job is running"); return; }
  uint32_t sec = server.hasArg("seconds") ? (uint32_t)server.arg("seconds").toInt() : 10;
  if (sec == 0) sec = 10;
  if (sec > 600) sec = 600;
  int pi = 1;
  if (server.hasArg("q")) { int t = presetIndexOf(server.arg("q")); if (t >= 0) pi = t; }
  bool save = server.hasArg("save") && (server.arg("save") == "1" || server.arg("save").equalsIgnoreCase("true"));
  char vp[64], ap[64];
  if (save) {
    if (!server.hasArg("name") || !simpleName(server.arg("name"))) { sendErr(400, "name_required", "save=1 requires name="); return; }
    if (g_sd_ok && !SD.exists(DIR_PERM)) SD.mkdir(DIR_PERM);
    snprintf(vp, sizeof(vp), "%s/%s.mjv", DIR_PERM, server.arg("name").c_str());
    snprintf(ap, sizeof(ap), "%s/%s.mja", DIR_PERM, server.arg("name").c_str());
  } else {
    snprintf(vp, sizeof(vp), "%s", F_VIDEO);
    snprintf(ap, sizeof(ap), "%s", F_VIDAUD);
  }
  char err[32] = "";
  if (!jobRecord(sec, pi, vp, ap, err, sizeof(err))) { sendErr(500, err); return; }
  sendOkExtra("\"file\":\"" + String(vp) + "\",\"audio\":\"" + String(ap) + "\",\"seconds\":" + String(sec));
}

// GET /audio?seconds=[&save=1&name=]
static void handleAudio() {
  if (jobWriting()) { sendErr(409, "busy", "another job is running"); return; }
  uint32_t sec = server.hasArg("seconds") ? (uint32_t)server.arg("seconds").toInt() : 10;
  if (sec == 0) sec = 10;
  if (sec > 600) sec = 600;
  bool save = server.hasArg("save") && (server.arg("save") == "1" || server.arg("save").equalsIgnoreCase("true"));
  char path[64];
  if (save) {
    if (!server.hasArg("name") || !simpleName(server.arg("name"))) { sendErr(400, "name_required", "save=1 requires name="); return; }
    if (g_sd_ok && !SD.exists(DIR_PERM)) SD.mkdir(DIR_PERM);
    snprintf(path, sizeof(path), "%s/%s.wav", DIR_PERM, server.arg("name").c_str());
  } else {
    snprintf(path, sizeof(path), "%s", F_AUDIO);
  }
  char err[32] = "";
  if (!jobAudio(sec, path, err, sizeof(err))) { sendErr(500, err); return; }
  sendOkExtra("\"file\":\"" + String(path) + "\",\"seconds\":" + String(sec));
}

// GET /scan[&save=1&name=]
static void handleScan() {
  if (jobWriting()) { sendErr(409, "busy", "another job is running"); return; }
  bool save = server.hasArg("save") && (server.arg("save") == "1" || server.arg("save").equalsIgnoreCase("true"));
  String name = server.hasArg("name") ? server.arg("name") : "";
  if (save && !simpleName(name)) { sendErr(400, "name_required", "save=1 requires a simple name="); return; }
  if (save && g_sd_ok && !SD.exists(DIR_PERM)) SD.mkdir(DIR_PERM);
  char err[32] = "";
  if (!jobScanStart(save, name.c_str(), err, sizeof(err))) { sendErr(500, err); return; }
  g_scanRun++;
  g_prefs.putUShort("scan_run", g_scanRun);
  sendOkExtra("\"shots\":" + String(SCAN_N) + ",\"dir\":\"" + String(save ? DIR_PERM : DIR_TMP) +
              "\",\"layout\":\"3x3 scan1..scan9, scan5=level\"");
}

// GET /bench?kb=N[&nd=1]  —— 纯网络吞吐：从 PSRAM 缓冲区狂写，完全跳过 SD
static void handleBench() {
  uint32_t kb = server.hasArg("kb") ? (uint32_t)server.arg("kb").toInt() : 1024;
  if (kb == 0) kb = 1024;
  if (kb > 16384) kb = 16384;
  bool nd = server.hasArg("nd") && server.arg("nd") == "1";
  uint32_t len = kb * 1024;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) { sendErr(500, "no_mem"); return; }
  memset(buf, 0x5A, 16384);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.setContentLength(len);
  server.send(200, "application/octet-stream", "");
  WiFiClient cl = server.client();
  cl.setNoDelay(nd);
  g_sndBufBytes = cl.availableForWrite();
  uint32_t t0 = millis();
  uint32_t sent = 0;
  while (sent < len) {
    size_t want = (len - sent) > 16384 ? 16384 : (size_t)(len - sent);
    size_t r = cl.write(buf, want);
    if (r == 0) break;
    sent += r;
  }
  uint32_t dt = millis() - t0;
  free(buf);
  g_benchBytes = sent; g_benchMs = dt;
  g_benchKbs = dt ? (uint32_t)((uint64_t)sent * 1000 / 1024 / dt) : 0;
  Serial.printf("BENCH nd=%d %u B / %u ms = %u KB/s\r\n", (int)nd, (unsigned)sent, (unsigned)dt, (unsigned)g_benchKbs);
}

// 抓包回调：统计速率分布（rate: 传统=500kbps 步进, HT=MCS 序号）
static void sniffCb(void *buf, wifi_promiscuous_pkt_type_t type) {
  if (type == WIFI_PKT_MGMT) g_sniffMgmt++;
  else if (type == WIFI_PKT_DATA) g_sniffData++;
  else if (type == WIFI_PKT_CTRL) g_sniffCtrl++;
  if (type != WIFI_PKT_DATA && type != WIFI_PKT_MGMT) return;
  wifi_promiscuous_pkt_t *pk = (wifi_promiscuous_pkt_t *)buf;
  uint8_t r = pk->rx_ctrl.rate;
  if (r < 32) {
    if (pk->rx_ctrl.sig_mode) g_htHist[r]++; else g_legacyHist[r]++;
    // 只看属于我们这条链路的帧：802.11 头 addr1=目的 addr2=源
    const uint8_t *f = pk->payload;
    if (memcmp(f + 4, g_myMac, 6) == 0 || (f[1] & 0x01)) {   // 发给板子（或是广播）
      g_toMeHist[r]++;
      g_toMeRssi = pk->rx_ctrl.rssi;
    }
    if (memcmp(f + 10, g_myMac, 6) == 0) g_fromMeHist[r]++;
  }
  g_sniffRssi = pk->rx_ctrl.rssi;
  g_sniffTotal++;
  g_sniffBytes += pk->rx_ctrl.sig_len;
}

// GET /sniff?ms=2000 —— 统计这段时间里空口上所有包的速率分布
// 1 Mbps 的传统帧每个要占 ~12 ms 空口；只要百分之一二的包是这种，空口就废了
static void handleSniff() {
  uint32_t ms = server.hasArg("ms") ? (uint32_t)server.arg("ms").toInt() : 2000;
  if (ms < 200) ms = 200;
  if (ms > 10000) ms = 10000;
  memset((void *)g_legacyHist, 0, sizeof(g_legacyHist));
  memset((void *)g_htHist, 0, sizeof(g_htHist));
  memset((void *)g_toMeHist, 0, sizeof(g_toMeHist));
  memset((void *)g_fromMeHist, 0, sizeof(g_fromMeHist));
  g_sniffTotal = 0; g_sniffBytes = 0; g_sniffMgmt = 0; g_sniffData = 0; g_sniffCtrl = 0;
  wifi_promiscuous_filter_t filt = { .filter_mask = WIFI_PROMIS_FILTER_MASK_ALL };
  esp_wifi_set_promiscuous_filter(&filt);
  esp_wifi_set_promiscuous_rx_cb(&sniffCb);
  esp_wifi_set_promiscuous(true);
  delay(ms);
  esp_wifi_set_promiscuous(false);

  // 估算空口占用：传统帧耗时 = (帧长*8 + 192) / rate_mbps
  double airMs = 0;
  uint32_t pkts = 0;
  String hist = "";
  for (int r = 0; r < 32; r++) {
    uint32_t n = g_legacyHist[r];
    if (n) {
      double mbps = (r + 1) * 0.5;
      airMs += (n * 1000.0) / ms * 0.0;   // 占位，下面按平均帧长算
      pkts += n;
      if (hist.length()) hist += ",";
      hist += "{\"rate\":\"" + String(mbps, 1) + "M\",\"pkts\":" + String(n) + "}";
    }
  }
  String ht = "";
  uint32_t htpkts = 0;
  for (int r = 0; r < 32; r++) {
    uint32_t n = g_htHist[r];
    if (n) {
      htpkts += n;
      if (ht.length()) ht += ",";
      ht += "{\"mcs\":" + String(r) + ",\"pkts\":" + String(n) + "}";
    }
  }
  // 按"每包平均 400 字节"粗估空口占用
  double avgLen = pkts ? (double)g_sniffBytes / (double)g_sniffTotal : 400;
  for (int r = 0; r < 32; r++) {
    uint32_t n = g_legacyHist[r];
    if (!n) continue;
    double mbps = (r + 1) * 0.5;
    airMs += (n * (avgLen * 8 + 192) / (mbps * 1000.0));
  }
  double util = ms ? airMs / ms * 100.0 : 0;

  String toMe = "", fromMe = "";
  uint32_t nTo = 0, nFrom = 0;
  for (int r = 0; r < 32; r++) {
    if (g_toMeHist[r]) { nTo += g_toMeHist[r]; if (toMe.length()) toMe += ","; toMe += "{\"r\":" + String((r + 1) * 0.5, 1) + ",\"n\":" + String((unsigned)g_toMeHist[r]) + "}"; }
    if (g_fromMeHist[r]) { nFrom += g_fromMeHist[r]; if (fromMe.length()) fromMe += ","; fromMe += "{\"r\":" + String((r + 1) * 0.5, 1) + ",\"n\":" + String((unsigned)g_fromMeHist[r]) + "}"; }
  }
  sendOkExtra("\"ms\":" + String(ms) + ",\"to_me_rates\":[" + toMe + "],\"from_me_rates\":[" + fromMe +
              "],\"to_me_pkts\":" + String(nTo) + ",\"from_me_pkts\":" + String(nFrom) +
              ",\"to_me_rssi\":" + String((int)g_toMeRssi) + ",\"mgmt\":" + String((unsigned)g_sniffMgmt) + ",\"data\":" + String((unsigned)g_sniffData) +
              ",\"total_pkts\":" + String((unsigned)g_sniffTotal) +
              ",\"legacy\":" + String(pkts) + ",\"ht\":" + String(htpkts) +
              ",\"avg_len\":" + String((int)avgLen) + ",\"rssi\":" + String((int)g_sniffRssi) +
              ",\"airtime_pct\":" + String(util, 1) +
              ",\"legacy_rates\":[" + hist + "],\"ht_mcs\":[" + ht + "]");
}

// POST /upbench  —— 纯网络**上行**吞吐（客户端往里灌，板子只读不写）
static void handleUpBench() {
  WiFiClient cl = server.client();
  uint32_t want = server.hasArg("kb") ? (uint32_t)server.arg("kb").toInt() * 1024 : 0;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t *)malloc(16384);
  uint32_t t0 = millis();
  uint32_t got = 0;
  uint32_t lastData = millis();
  while (want ? got < want : true) {
    size_t avail = cl.available();
    if (avail == 0) {
      if (millis() - lastData > 3000) break;       // 3 s 没数据就收工
      delay(1);
      continue;
    }
    size_t n = cl.read(buf, avail > 16384 ? 16384 : avail);
    if (n == 0) break;
    got += n;
    lastData = millis();
  }
  uint32_t dt = millis() - t0;
  g_upBytes = got; g_upMs = dt;
  g_upKbs = dt ? (uint32_t)((uint64_t)got * 1000 / 1024 / dt) : 0;
  free(buf);
  Serial.printf("UPBENCH %u B / %u ms = %u KB/s\r\n", (unsigned)got, (unsigned)dt, (unsigned)g_upKbs);
  sendOkExtra("\"bytes\":" + String(got) + ",\"ms\":" + String(dt) + ",\"kbs\":" + String(g_upKbs));
}

// GET /sdbench?f=/TMP/video.mjv  —— 纯 SD 读吞吐
static void handleSdBench() {
  if (!g_sd_ok) { sendErr(503, "sd_not_ready"); return; }
  if (jobWriting()) { sendErr(409, "busy"); return; }
  String f = server.hasArg("f") ? server.arg("f") : String(F_VIDEO);
  if (!f.startsWith("/")) f = "/" + f;
  if (!SD.exists(f)) { String m = String("no such file: ") + f; sendErr(404, "not_found", m.c_str()); return; }
  File h = SD.open(f, FILE_READ);
  if (!h) { sendErr(500, "cannot_open"); return; }
  uint8_t *buf = (uint8_t *)heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t *)malloc(32768);
  uint32_t t0 = millis();
  uint32_t total = 0;
  for (;;) {
    size_t r = h.read(buf, 32768);
    if (r == 0) break;
    total += r;
  }
  uint32_t dt = millis() - t0;
  h.close();
  free(buf);
  g_sdBytes = total; g_sdMs = dt;
  g_sdKbs = dt ? (uint32_t)((uint64_t)total * 1000 / 1024 / dt) : 0;
  sendOkExtra("\"file\":\"" + f + "\",\"bytes\":" + String(total) + ",\"ms\":" + String(dt) +
              ",\"kbs\":" + String(g_sdKbs));
}

// GET /transcode[?src=/TMP/video.mjv][&audio=/TMP/video.mja][&save=1&name=]
// 把板上的 .mjv(+.mja) 封成 AVI 写到 SD。任务在独立任务里跑，状态=transcoding，
// 期间 writing=true，/download 会自动回 409 wait_for_write。
static void handleTranscode() {
  if (jobWriting()) { sendErr(409, "busy", "another job is running"); return; }
  if (!g_sd_ok) { sendErr(503, "sd_not_ready"); return; }
  String src = server.hasArg("src") ? server.arg("src") : String(F_VIDEO);
  if (!src.startsWith("/")) src = "/" + src;
  if (src.indexOf("..") >= 0) { sendErr(400, "bad_name"); return; }
  if (!SD.exists(src)) { String m = String("no such file: ") + src; sendErr(404, "not_found", m.c_str()); return; }

  String aud = server.hasArg("audio") ? server.arg("audio") : src;
  if (!server.hasArg("audio")) {
    int dot = aud.lastIndexOf('.');
    if (dot > 0) aud = aud.substring(0, dot) + ".mja";
  }
  if (!aud.startsWith("/")) aud = "/" + aud;
  if (aud.indexOf("..") >= 0) { sendErr(400, "bad_name"); return; }
  bool hasAud = SD.exists(aud);

  bool save = server.hasArg("save") && (server.arg("save") == "1" || server.arg("save").equalsIgnoreCase("true"));
  char outPath[64];
  if (save) {
    if (!server.hasArg("name") || !simpleName(server.arg("name"))) {
      sendErr(400, "name_required", "save=1 requires name=");
      return;
    }
    if (!SD.exists(DIR_PERM)) SD.mkdir(DIR_PERM);
    snprintf(outPath, sizeof(outPath), "%s/%s.avi", DIR_PERM, server.arg("name").c_str());
  } else {
    snprintf(outPath, sizeof(outPath), "%s", DIR_TMP "/video.avi");
  }

  TransJob *j = (TransJob *)malloc(sizeof(TransJob));
  if (!j) { sendErr(500, "no_mem"); return; }
  memset(j, 0, sizeof(TransJob));
  snprintf(j->vp, sizeof(j->vp), "%s", src.c_str());
  if (hasAud) snprintf(j->ap, sizeof(j->ap), "%s", aud.c_str());
  snprintf(j->out, sizeof(j->out), "%s", outPath);

  g_state = JOB_TRANSCODE;
  g_jobStartMs = millis();
  g_frames = 0; g_bytes = 0; g_progress = 0;
  snprintf(g_msg, sizeof(g_msg), "transcoding %s", src.c_str());
  if (xTaskCreatePinnedToCore(transcodeTaskFn, "transcode", 8192, j, 2, nullptr, 0) != pdPASS) {
    free(j);
    g_state = JOB_IDLE;
    sendErr(500, "task_failed");
    return;
  }
  sendOkExtra("\"src\":\"" + src + "\",\"audio\":\"" + String(hasAud ? aud.c_str() : "") +
              "\",\"out\":\"" + String(outPath) + "\"");
}

static void handleStop() {
  if (g_state == JOB_RECORD) jobStopRecord();
  else if (g_state == JOB_AUDIO) jobStopAudio();
  else if (g_state == JOB_SCAN) {
    g_ax[0].active = false; g_ax[1].active = false;
    g_state = JOB_DONE;
    snprintf(g_msg, sizeof(g_msg), "scan aborted at %d/%d", g_scanIdx, SCAN_N);
  } else if (g_state == JOB_MOVE) {
    g_ax[0].active = false; g_ax[1].active = false;
    g_state = JOB_DONE;
    snprintf(g_msg, sizeof(g_msg), "move aborted");
  }
  sendOkExtra("");
}

// GET /move?pitch=&yaw=[&speed=&accel=]
// 注意：一次只动一个轴（pitch 优先）。要两个轴就调两次。
static void handleMove() {
  if (!g_pca_ok) { sendErr(503, "no_gimbal"); return; }
  if (jobWriting()) { sendErr(409, "busy", "another job is running"); return; }
  bool hasP = server.hasArg("pitch"), hasY = server.hasArg("yaw");
  if (!hasP && !hasY) { sendErr(400, "no_target", "need pitch= and/or yaw="); return; }
  // 不给就用手册里的上限（g_capSpeed/g_capAccel），别在请求层再写死一个更慢的默认值
  float speed = server.hasArg("speed") ? server.arg("speed").toFloat() : 0;
  float accel = server.hasArg("accel") ? server.arg("accel").toFloat() : 0;
  // 两个轴在 PCA9685 上是独立通道：同时给就同时走（对角移动只花 max(轴向时间)）
  bool ok = false;
  if (hasP) ok = axisStart(CH_PITCH, server.arg("pitch").toFloat(), speed, accel) || ok;
  if (hasY) ok = axisStart(CH_YAW, server.arg("yaw").toFloat(), speed, accel) || ok;
  if (!ok) { sendErr(503, "gimbal_unavailable"); return; }
  g_state = JOB_MOVE;
  g_progress = 0;
  snprintf(g_msg, sizeof(g_msg), "moving pitch=%.1f yaw=%.1f", g_ax[CH_PITCH].active ? g_ax[CH_PITCH].targetDeg : g_pose[CH_PITCH],
           g_ax[CH_YAW].active ? g_ax[CH_YAW].targetDeg : g_pose[CH_YAW]);
  String extra = "\"target\":{\"pitch\":" + String(g_ax[CH_PITCH].active ? g_ax[CH_PITCH].targetDeg : g_pose[CH_PITCH], 1) +
                 ",\"yaw\":" + String(g_ax[CH_YAW].active ? g_ax[CH_YAW].targetDeg : g_pose[CH_YAW], 1) + "}";
  sendOkExtra(extra);
}

// GET /golevel
static void handleGoLevel() {
  if (!g_pca_ok) { sendErr(503, "no_gimbal"); return; }
  if (jobWriting()) { sendErr(409, "busy"); return; }
  gotoParallel(g_level[0], g_level[1]);
  g_state = JOB_MOVE;
  snprintf(g_msg, sizeof(g_msg), "going to level");
  sendOkExtra("");
}

// GET /level?pitch=&yaw=  把当前姿态记为平视（内存）
static void handleLevel() {
  if (server.hasArg("pitch")) g_level[0] = server.arg("pitch").toFloat();
  if (server.hasArg("yaw")) g_level[1] = server.arg("yaw").toFloat();
  sendOkExtra("\"level\":{\"pitch\":" + String(g_level[0], 1) + ",\"yaw\":" + String(g_level[1], 1) + "}");
}

// GET /save  写 NVS
static void handleSave() {
  g_prefs.putFloat("lvl_pitch", g_level[0]);
  g_prefs.putFloat("lvl_yaw", g_level[1]);
  g_prefs.putBool("level_saved", true);
  g_levelSaved = true;
  sendOkExtra("\"level\":{\"pitch\":" + String(g_level[0], 1) + ",\"yaw\":" + String(g_level[1], 1) + "}");
}

// GET /sensor[?preset=auto|lowlight]
static void handleSensor() {
  if (server.hasArg("preset")) {
    String p = server.arg("preset");
    if (p.equalsIgnoreCase("lowlight")) g_senPreset = 1;
    else if (p.equalsIgnoreCase("auto")) g_senPreset = 0;
    else { sendErr(400, "bad_preset", "preset must be auto|lowlight"); return; }
    g_prefs.putInt("sen_preset", g_senPreset);
    if (g_cam_ok) camApplyPreset(g_presetIdx);
    delay(200);
  }
  sendOkExtra("\"sensor\":\"" + String(g_senPreset == 1 ? "lowlight" : "auto") + "\"");
}

// GET /config[?speed=&accel=&jerk=&pitchmin=&pitchmax=&yawmin=&yawmax=]
static void handleConfig() {
  if (server.hasArg("speed")) { float v = server.arg("speed").toFloat(); if (v > 0) g_capSpeed = fminf(v, HARD_SPEED); g_prefs.putFloat("cap_speed", g_capSpeed); }
  if (server.hasArg("accel")) { float v = server.arg("accel").toFloat(); if (v > 0) g_capAccel = fminf(v, HARD_ACCEL); g_prefs.putFloat("cap_accel", g_capAccel); }
  if (server.hasArg("bw")) {
    g_bw40 = server.arg("bw").toInt() == 40;
    g_prefs.putBool("bw40", g_bw40);
    esp_wifi_set_bandwidth(WIFI_IF_STA, g_bw40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
  }
  if (server.hasArg("jerk")) { float v = server.arg("jerk").toFloat(); if (v > 0) g_capJerk = fminf(v, HARD_JERK); g_prefs.putFloat("cap_jerk", g_capJerk); }
  if (server.hasArg("pitchmin")) { g_pitchMin = server.arg("pitchmin").toFloat(); g_prefs.putFloat("pitch_min", g_pitchMin); }
  if (server.hasArg("pitchmax")) { g_pitchMax = server.arg("pitchmax").toFloat(); g_prefs.putFloat("pitch_max", g_pitchMax); }
  if (server.hasArg("yawmin")) { g_yawMin = server.arg("yawmin").toFloat(); g_prefs.putFloat("yaw_min", g_yawMin); }
  if (server.hasArg("yawmax")) { g_yawMax = server.arg("yawmax").toFloat(); g_prefs.putFloat("yaw_max", g_yawMax); }
  String j = "\"speed\":" + String(g_capSpeed, 1) + ",\"accel\":" + String(g_capAccel, 1) + ",\"jerk\":" + String(g_capJerk, 1) +
             ",\"pitch\":[" + String(g_pitchMin, 0) + "," + String(g_pitchMax, 0) + "]" +
             ",\"yaw\":[" + String(g_yawMin, 0) + "," + String(g_yawMax, 0) + "]";
  sendOkExtra(j);
}

// GET /files  —— 列出 /TMP 与 /PERM
static void handleFiles() {
  if (!g_sd_ok) { sendErr(503, "sd_not_ready"); return; }
  // 写卡期间不列目录：SD 库不是线程安全的，转码任务正在读写，同时开目录会打架
  if (jobWriting()) { sendOkExtra("\"files\":[]"); return; }
  String j = "\"files\":[";
  bool first = true;
  const char *dirs[2] = { DIR_TMP, DIR_PERM };
  for (int d = 0; d < 2; d++) {
    if (!SD.exists(dirs[d])) continue;
    File root = SD.open(dirs[d]);
    File f = root.openNextFile();
    while (f) {
      if (!f.isDirectory()) {
        String name = String(f.name());
        if (!name.startsWith("/")) name = String(dirs[d]) + "/" + name;
        if (!first) j += ",";
        j += "{\"name\":\"" + name + "\",\"size\":" + String((unsigned)f.size()) + "}";
        first = false;
      }
      f = root.openNextFile();
    }
    root.close();
  }
  j += "]";
  sendOkExtra(j);
}

// GET /download?f=/TMP/frame.jpg[&start=&len=]
// 固件正在写 SD 时直接拒绝（避免读到半截文件）
static void handleDownload() {
  if (!g_sd_ok) { sendErr(503, "sd_not_ready"); return; }
  if (jobWriting()) { sendErr(409, "wait_for_write", "board is writing to SD, retry after the job finishes"); return; }
  if (!server.hasArg("f")) { sendErr(400, "missing_f"); return; }
  String name = server.arg("f");
  if (!name.startsWith("/")) name = "/" + name;
  if (name.indexOf("..") >= 0) { sendErr(400, "bad_name"); return; }
  if (!SD.exists(name)) { sendErr(404, "not_found"); return; }
  File f = SD.open(name, FILE_READ);
  if (!f) { sendErr(500, "cannot_open"); return; }
  uint32_t sz = f.size();
  uint32_t start = server.hasArg("start") ? (uint32_t)server.arg("start").toInt() : 0;
  uint32_t len = server.hasArg("len") ? (uint32_t)server.arg("len").toInt() : 0;
  if (start > sz) start = sz;
  if (len == 0 || start + len > sz) len = sz - start;
  if (start > 0) f.seek(start);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.setContentLength(len);
  server.send(200, "application/octet-stream", "");
  WiFiClient c = server.client();
  uint8_t *buf = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) buf = (uint8_t *)malloc(16384);
  if (buf) {
    uint32_t sent = 0;
    while (sent < len) {
      size_t want = (len - sent) > 16384 ? 16384 : (size_t)(len - sent);
      size_t r = f.read(buf, want);
      if (r == 0) break;
      c.write(buf, r);
      sent += r;
    }
    free(buf);
  }
  f.close();
  c.flush();
}

// GET /delete?f=
static void handleDelete() {
  if (!g_sd_ok) { sendErr(503, "sd_not_ready"); return; }
  if (jobWriting()) { sendErr(409, "wait_for_write"); return; }
  if (!server.hasArg("f")) { sendErr(400, "missing_f"); return; }
  String name = server.arg("f");
  if (!name.startsWith("/")) name = "/" + name;
  if (name.indexOf("..") >= 0) { sendErr(400, "bad_name"); return; }
  if (!SD.exists(name)) { sendErr(404, "not_found"); return; }
  bool ok = SD.remove(name);
  sendJson(ok ? "{\"ok\":true,\"file\":\"" + name + "\"}" : "{\"ok\":false,\"err\":\"remove_failed\"}", ok ? 200 : 500);
}

// GET /wifi ; /wifi/info ; /wifi/reconnect
static void handleWifiCfg() {
  if (server.hasArg("ssid")) {
    String s = server.arg("ssid");
    s.toCharArray(g_ssid, sizeof(g_ssid));
    g_prefs.putString("ssid", s);
    if (server.hasArg("pass")) {
      String p = server.arg("pass");
      p.toCharArray(g_pass, sizeof(g_pass));
      g_prefs.putString("pass", p);
    }
  }
  sendOkExtra("\"ssid\":\"" + String(g_ssid) + "\"");
}
static void handleWifiInfo() {
  sendOkExtra("\"ssid\":\"" + String(WiFi.SSID()) + "\",\"rssi\":" + String(WiFi.RSSI()) +
              ",\"ip\":\"" + WiFi.localIP().toString() + "\",\"channel\":" + String(WiFi.channel()) +
              ",\"bw\":\"" + String(g_bw40 ? "HT40" : "HT20") + "\"");
}
static void handleWifiReconnect() {
  sendOkExtra("\"note\":\"reconnecting\"");
  delay(300);
  WiFi.reconnect();
}

// WiFi 看门狗：掉线就自己重连（没有这个，一旦掉线板子就彻底失联，只能 USB 救）
static uint32_t g_lastConnectedMs = 0;
static void wifiStep() {
  if (WiFi.status() == WL_CONNECTED) {
    g_lastConnectedMs = millis();
    return;
  }
  if (millis() - g_lastConnectedMs > 15000) {
    g_lastConnectedMs = millis();
    Serial.println("WIFI: watchdog reconnect");
    WiFi.disconnect(false, false);
    delay(100);
    WiFi.begin(g_ssid, g_pass);
  }
}

// ==== EMBEDDED-WEBUI-BEGIN (由 tools/embed-webui.mjs 生成，别手改这一段) ====
// GET /wifi/ps —— **只**关省电，不碰带宽（用来验证带宽设置会不会把省电重置回去）
static void handleWifiPs() {
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
  esp_wifi_get_ps(&ps);
  wifi_bandwidth_t bw = WIFI_BW_HT20;
  esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
  int8_t txp = 0;
  esp_wifi_get_max_tx_power(&txp);
  sendOkExtra("\"ps\":\"" + String(ps == WIFI_PS_NONE ? "NONE" : (ps == WIFI_PS_MIN_MODEM ? "MIN_MODEM" : "MAX_MODEM")) +
              "\",\"bw\":\"" + String(bw == WIFI_BW_HT40 ? "HT40" : "HT20") +
              "\",\"tx_power_dbm\":" + String(txp / 4.0, 2));
}

// GET /wifi/tune[?bw=20|40] —— 重新套用所有提速参数，并回读"实际生效"的值
static void handleWifiTune() {
  if (server.hasArg("bw")) {
    g_bw40 = server.arg("bw").toInt() == 40;
    g_prefs.putBool("bw40", g_bw40);
  }
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_max_tx_power(80);                       // 0.25 dBm 步进, 80 = 20 dBm
  esp_wifi_set_bandwidth(WIFI_IF_STA, g_bw40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
  // 回读
  wifi_ps_type_t ps = WIFI_PS_MIN_MODEM;
  esp_wifi_get_ps(&ps);
  int8_t txp = 0;
  esp_wifi_get_max_tx_power(&txp);
  wifi_bandwidth_t bw = WIFI_BW_HT20;
  esp_wifi_get_bandwidth(WIFI_IF_STA, &bw);
  wifi_ap_record_t ap;
  uint8_t phy = 0; int ch = 0, ch2 = 0;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    phy = (ap.phy_11b ? 1 : 0) | (ap.phy_11g ? 2 : 0) | (ap.phy_11n ? 4 : 0);
    ch = ap.primary; ch2 = ap.second;
  }
  sendOkExtra("\"ps\":" + String((int)ps) + ",\"ps_name\":\"" +
              String(ps == WIFI_PS_NONE ? "NONE" : (ps == WIFI_PS_MIN_MODEM ? "MIN_MODEM" : "MAX_MODEM")) +
              "\",\"tx_power\":" + String((int)txp) + ",\"bw\":\"" + String(bw == WIFI_BW_HT40 ? "HT40" : "HT20") +
              "\",\"ap_phy\":\"" + String((phy & 1) ? "b" : "") + String((phy & 2) ? "g" : "") + String((phy & 4) ? "n" : "") +
              "\",\"channel\":" + String(ch));
}

static const char PAGE[] PROGMEM = R"WEBUI(
<!doctype html>
<html lang="zh">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>gimbal 控制台</title>
<style>
  :root{--bg:#12141a;--card:#1b1e26;--line:#2a2f3a;--fg:#e8eaed;--dim:#9aa3b2;--acc:#4c8dff;--ok:#3ddc84;--warn:#ffb020;--bad:#ff5d5d}
  *{box-sizing:border-box}
  body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.5 system-ui,-apple-system,"Segoe UI",sans-serif;padding:14px;max-width:880px;margin:0 auto}
  h1{font-size:16px;margin:0 0 10px;font-weight:600;letter-spacing:.3px}
  h1 small{color:var(--dim);font-weight:400;margin-left:8px;font-size:12px}
  .card{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:12px;margin-bottom:10px}
  .card h2{font-size:13px;margin:0 0 10px;color:var(--dim);font-weight:600;letter-spacing:.5px;text-transform:uppercase}
  .row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}
  .row+.row{margin-top:8px}
  button{background:#242936;color:var(--fg);border:1px solid var(--line);border-radius:7px;padding:7px 12px;font:inherit;cursor:pointer}
  button:hover:not(:disabled){border-color:#3d5680;background:#2b3242}
  button:disabled{opacity:.45;cursor:not-allowed}
  button.pri{background:var(--acc);border-color:var(--acc);color:#08101f;font-weight:600}
  button.pri:hover:not(:disabled){background:#6ba0ff}
  button.danger{color:var(--bad);border-color:#4a2a2e}
  a.btn{display:inline-block;background:#242936;color:var(--fg);border:1px solid var(--line);border-radius:7px;padding:7px 12px;font:inherit;cursor:pointer;text-decoration:none}
  a.btn:hover{border-color:#3d5680;background:#2b3242}
  a.btn.small{padding:3px 8px;font-size:12px}
  a.btn.danger{color:var(--bad);border-color:#4a2a2e;margin-left:6px}
  select,input[type=number],input[type=text]{background:#12151c;color:var(--fg);border:1px solid var(--line);border-radius:7px;padding:6px 8px;font:inherit}
  input[type=range]{accent-color:var(--acc);width:100%}
  label{color:var(--dim);font-size:12px}
  .kv{display:grid;grid-template-columns:auto 1fr;gap:2px 10px;font-size:12.5px;font-variant-numeric:tabular-nums}
  .kv b{color:var(--dim);font-weight:500}
  .pill{display:inline-block;padding:1px 7px;border-radius:99px;font-size:11.5px;border:1px solid var(--line)}
  .pill.ok{color:var(--ok);border-color:#20452f}
  .pill.warn{color:var(--warn);border-color:#4a3a18}
  .pill.bad{color:var(--bad);border-color:#4a2a2e}
  #shotWrap{display:none;margin-top:10px}
  #shotBox{position:relative;background:#000;border-radius:8px;overflow:hidden;display:grid;place-items:center;aspect-ratio:3/4;max-height:60vh}
  #shot{max-width:100%;max-height:100%;transform:rotate(90deg);transition:none}
  .grid9{display:grid;grid-template-columns:repeat(3,1fr);gap:6px;margin-top:10px}
  .grid9 figure{margin:0;position:relative;background:#000;border-radius:6px;overflow:hidden;aspect-ratio:3/4;display:grid;place-items:center}
  .grid9 img{max-width:100%;max-height:100%;transform:rotate(90deg)}
  .grid9 figcaption{position:absolute;left:4px;top:2px;font-size:10.5px;color:#fff;text-shadow:0 1px 3px #000;font-weight:600}
  table{width:100%;border-collapse:collapse;font-size:12.5px;font-variant-numeric:tabular-nums}
  th,td{text-align:left;padding:5px 6px;border-bottom:1px solid var(--line)}
  th{color:var(--dim);font-weight:500;font-size:11.5px;text-transform:uppercase}
  td.n{text-align:right;color:var(--dim)}
  #log{font:11.5px/1.5 ui-monospace,Consolas,monospace;color:var(--dim);max-height:120px;overflow:auto;white-space:pre-wrap}
  #toast{position:fixed;left:50%;bottom:18px;transform:translateX(-50%);background:#242936;border:1px solid var(--line);padding:8px 14px;border-radius:8px;font-size:12.5px;opacity:0;transition:.2s;pointer-events:none;max-width:90vw}
  #toast.on{opacity:1}
  #viewer{position:fixed;inset:0;background:#000e;display:none;place-items:center;padding:16px;z-index:9}
  #viewer.on{display:grid}
  #viewer img{max-width:100%;max-height:100%;transform:rotate(90deg)}
  details summary{cursor:pointer;color:var(--dim);font-size:12px}
  code{font:11.5px ui-monospace,Consolas,monospace;color:#9fd0ff}
</style>

<h1>gimbal-api/2.0 <small id="fwline">连接中…</small></h1>

<div class="card">
  <h2>状态</h2>
  <div class="kv">
    <b>state</b><span id="st-state">—</span>
    <b>msg</b><span id="st-msg">—</span>
    <b>pose</b><span id="st-pose">—</span>
    <b>网络</b><span id="st-net">—</span>
    <b>资源</b><span id="st-res">—</span>
  </div>
</div>

<div class="card">
  <h2>云台</h2>
  <div class="row"><label style="width:52px">pitch</label><span id="pv-pitch" style="width:44px;text-align:right">—</span></div>
  <input type="range" id="sl-pitch" min="10" max="170" step="1" value="31">
  <div class="row"><label style="width:52px">yaw</label><span id="pv-yaw" style="width:44px;text-align:right">—</span></div>
  <input type="range" id="sl-yaw" min="25" max="155" step="1" value="101">
  <div class="row">
    <button class="pri" onclick="applyPose()">移动到该角度</button>
    <button onclick="goLevel()">回平视</button>
    <button onclick="jog('pitch',-10)">↑ pitch-10</button>
    <button onclick="jog('pitch',10)">↓ pitch+10</button>
    <button onclick="jog('yaw',-10)">← yaw-10</button>
    <button onclick="jog('yaw',10)">→ yaw+10</button>
  </div>
</div>

<div class="card">
  <h2>拍照（写 SD，再单独下载）</h2>
  <div class="row">
    <select id="q">
      <option value="normal" selected>normal 1600×1200 q10</option>
      <option value="high">high 1600×1200 q4</option>
      <option value="fast">fast 640×480 q20</option>
    </select>
    <button class="pri" onclick="cap()">拍一张</button>
    <button onclick="capPerm()">存为永久…</button>
    <button onclick="loadShot()">重新载入 /TMP/frame.jpg</button>
  </div>
  <div id="shotWrap">
    <div id="shotBox"><img id="shot" alt=""></div>
    <div class="row" style="margin-top:6px">
      <span id="shotInfo" class="pill"></span>
      <a id="shotDl" class="btn" href="#" download>下载这张</a>
    </div>
  </div>
</div>

<div class="card">
  <h2>九宫格扫描（3×3）</h2>
  <div class="row">
    <button class="pri" onclick="scan()">扫一轮（约 17 s）</button>
    <button onclick="scanPerm()">存为永久…</button>
    <span id="scanProg" class="pill"></span>
  </div>
  <div class="grid9" id="grid9"></div>
</div>

<div class="card">
  <h2>录像 / 录音</h2>
  <div class="row">
    <label>秒数</label><input type="number" id="secs" value="10" min="1" max="600" style="width:80px">
    <select id="rq">
      <option value="normal">normal</option>
      <option value="fast" selected>fast</option>
      <option value="high">high</option>
    </select>
    <button class="pri" onclick="rec()">开始录像</button>
    <button onclick="aud()">录音</button>
    <button class="danger" data-keep="1" onclick="stopJob()">停止</button>
  </div>
  <div class="row" style="margin-top:6px">
    <button data-keep="1" onclick="transcode()">板端转 AVI</button>
    <button data-keep="1" onclick="transcodePerm()">转并存永久…</button>
    <span id="aviInfo" class="pill"></span>
  </div>
  <div class="row" style="margin-top:6px"><span class="pill" id="jobInfo">空闲</span></div>
</div>

<div class="card">
  <h2>传感器 / 运动参数</h2>
  <div class="row">
    <button onclick="sensor('auto')">auto</button>
    <button onclick="sensor('lowlight')">lowlight（弱光）</button>
    <span id="sensorNow" class="pill"></span>
  </div>
  <div class="row" style="margin-top:8px">
    <label>speed °/s</label><input type="number" id="spd" value="85" min="5" max="90" style="width:76px">
    <label>accel °/s²</label><input type="number" id="acc" value="180" min="10" max="180" style="width:80px">
    <button onclick="setCfg()">应用</button>
  </div>
</div>

<div class="card">
  <h2>SD 卡文件</h2>
  <div class="row"><button onclick="listFiles()">刷新列表</button><span id="fileCount" class="pill"></span></div>
  <table id="files"><thead><tr><th>文件</th><th class="n">大小</th><th></th></tr></thead><tbody></tbody></table>
</div>

<div class="card">
  <h2>日志</h2>
  <div id="log"></div>
  <details style="margin-top:8px"><summary>HTTP API 一览</summary>
    <div id="api" style="margin-top:6px;color:var(--dim);font-size:12px"></div>
  </details>
</div>

<div id="toast"></div>
<div id="viewer" onclick="this.classList.remove('on')"><img id="viewerImg" alt=""></div>

<script>
const $ = (id) => document.getElementById(id)
let last = null
let polling = true

function toast(msg, ms) {
  const t = $('toast'); t.textContent = msg; t.classList.add('on')
  clearTimeout(t._h); t._h = setTimeout(() => t.classList.remove('on'), ms || 2200)
}
function log(line) {
  const el = $('log')
  el.textContent = (new Date().toLocaleTimeString() + '  ' + line + '\n' + el.textContent).slice(0, 4000)
}
async function api(path, params) {
  const u = new URL(path, location.origin)
  if (params) for (const k in params) u.searchParams.set(k, params[k])
  const r = await fetch(u, { cache: 'no-store' })
  const text = await r.text()
  let body = null
  try { body = JSON.parse(text) } catch (e) { body = { raw: text } }
  if (!r.ok) throw new Error((body && (body.err || body.msg)) || ('HTTP ' + r.status))
  return body
}
// 板端在写 SD 时会回 409 wait_for_write：等它写完
async function apiWait(path, params, tries) {
  const n = tries || 40
  for (let i = 0; i < n; i++) {
    try { return await api(path, params) } catch (e) {
      if (/wait_for_write|busy/i.test(e.message)) { await new Promise(r => setTimeout(r, 600)); continue }
      throw e
    }
  }
  throw new Error('板端一直在写 SD')
}

function busy() { return last && (last.writing || last.state === 'capturing' || last.state === 'recording' || last.state === 'recording_audio' || last.state === 'scanning' || last.state === 'moving') }
function lock(on) { document.querySelectorAll('button').forEach(b => { if (!b.dataset.keep) b.disabled = !!on }) }

function paint(s) {
  last = s
  $('fwline').textContent = s.fw + ' · ' + (s.ip || '')
  $('st-state').innerHTML = '<span class="pill ' + (s.state === 'done' || s.state === 'idle' ? 'ok' : (s.state === 'error' ? 'bad' : 'warn')) + '">' + s.state + '</span>' +
    (s.writing ? ' <span class="pill warn">写 SD 中</span>' : '') + (s.busy ? ' <span class="pill warn">busy</span>' : '')
  $('st-msg').textContent = s.msg || ''
  $('st-pose').textContent = 'pitch ' + s.gimbal.pitch + ' / yaw ' + s.gimbal.yaw + (s.gimbal.moving ? '  (移动中)' : '')
  $('st-net').textContent = 'rssi ' + s.rssi + ' dBm'
  $('st-res').textContent = 'heap ' + Math.round(s.heap / 1024) + ' KB · uptime ' + Math.round(s.uptime_ms / 1000) + ' s'
  $('jobInfo').textContent = s.state + (s.progress ? ' ' + Math.round(s.progress * 100) + '%' : '') + (s.bytes ? ' · ' + (s.bytes / 1024).toFixed(0) + ' KB · ' + s.frames + ' 帧' : '')
  $('sensorNow').textContent = s.sensor
  if (!document.activeElement || document.activeElement.tagName !== 'INPUT') {
    $('sl-pitch').value = s.gimbal.pitch
    $('sl-yaw').value = s.gimbal.yaw
    $('pv-pitch').textContent = s.gimbal.pitch
    $('pv-yaw').textContent = s.gimbal.yaw
  }
  lock(busy())
  if (s.state === 'scanning') $('scanProg').textContent = '扫描 ' + Math.round((s.progress || 0) * 9) + '/9'
}

async function poll() {
  if (!polling) return
  try { paint(await api('/status')) } catch (e) { $('fwline').textContent = '离线：' + e.message; }
  setTimeout(poll, 1000)
}

async function applyPose() {
  try {
    await api('/move', { pitch: $('sl-pitch').value, yaw: $('sl-yaw').value })
    log('move pitch=' + $('sl-pitch').value + ' yaw=' + $('sl-yaw').value)
    toast('移动中…')
  } catch (e) { toast('失败：' + e.message) }
}
async function goLevel() {
  try { await api('/golevel'); toast('回平视'); log('golevel') } catch (e) { toast('失败：' + e.message) }
}
async function jog(axis, d) {
  try {
    const s = await api('/status')
    const v = Math.round(s.gimbal[axis] + d)
    const p = {}; p[axis] = v
    await api('/move', p)
    log('jog ' + axis + ' -> ' + v)
  } catch (e) { toast('失败：' + e.message) }
}

function fitShot(img) {
  const box = img.parentElement
  if (!box.clientWidth) return
  const s = Math.min(box.clientWidth / img.naturalHeight, box.clientHeight / img.naturalWidth)
  img.style.width = Math.round(img.naturalWidth * s) + 'px'
  img.style.height = Math.round(img.naturalHeight * s) + 'px'
}
$('shot').addEventListener('load', function () { fitShot(this); $('shotWrap').style.display = 'block' })
window.addEventListener('resize', function () { const i = $('shot'); if (i.naturalWidth) fitShot(i) })

function loadShot() {
  const url = '/download?f=/TMP/frame.jpg&t=' + Date.now()
  $('shot').src = url
  $('shotDl').href = url
  $('shotInfo').textContent = '重新载入 /TMP/frame.jpg'
}
async function cap() {
  try {
    toast('拍摄中…')
    const r = await api('/capture', { q: $('q').value })
    log('capture ' + r.file + ' ' + r.bytes + ' B @ ' + r.pitch + '/' + r.yaw)
    loadShot()
    $('shotInfo').textContent = r.file + ' · ' + (r.bytes / 1024).toFixed(0) + ' KB · ' + r.preset
    listFiles()
  } catch (e) { toast('失败：' + e.message); log('capture 失败 ' + e.message) }
}
async function capPerm() {
  const name = prompt('永久文件名（不含扩展名，存到 /PERM/）', 'shot_' + new Date().toISOString().slice(11, 19).replace(/:/g, ''))
  if (!name) return
  try {
    const r = await api('/capture', { q: $('q').value, save: 1, name: name })
    toast('已存 ' + r.file); $('shotInfo').textContent = r.file + ' · ' + (r.bytes / 1024).toFixed(0) + ' KB'
    $('shot').src = '/download?f=' + encodeURIComponent(r.file) + '&t=' + Date.now()
    $('shotDl').href = '/download?f=' + encodeURIComponent(r.file)
    listFiles()
  } catch (e) { toast('失败：' + e.message) }
}

function renderGrid(names) {
  const g = $('grid9')
  g.innerHTML = ''
  names.forEach(function (n) {
    const fig = document.createElement('figure')
    const img = document.createElement('img')
    img.loading = 'lazy'
    img.src = '/download?f=' + encodeURIComponent(n) + '&t=' + Date.now()
    img.addEventListener('load', function () { fitShot(this) })
    img.onclick = function () { $('viewerImg').src = img.src; $('viewer').classList.add('on') }
    const cap = document.createElement('figcaption')
    cap.textContent = n.split('/').pop().replace('.jpg', '')
    fig.appendChild(img); fig.appendChild(cap)
    g.appendChild(fig)
  })
}
async function scan() {
  try {
    toast('开始扫描…'); $('grid9').innerHTML = ''
    await api('/scan')
    log('scan started')
  } catch (e) { toast('失败：' + e.message) }
}
async function scanPerm() {
  const name = prompt('永久扫描前缀（9 张存为 /PERM/<前缀>_1..9.jpg）', 'room')
  if (!name) return
  try { await api('/scan', { save: 1, name: name }); toast('扫描中（存永久）') } catch (e) { toast('失败：' + e.message) }
}
async function rec() {
  try {
    const r = await api('/record', { seconds: $('secs').value, q: $('rq').value })
    toast('录像中 ' + r.seconds + ' s'); log('record ' + r.file)
    setTimeout(listFiles, (Number($('secs').value) + 2) * 1000)
  } catch (e) { toast('失败：' + e.message) }
}
async function aud() {
  try {
    const r = await api('/audio', { seconds: $('secs').value })
    toast('录音中 ' + r.seconds + ' s'); log('audio ' + r.file)
    setTimeout(listFiles, (Number($('secs').value) + 2) * 1000)
  } catch (e) { toast('失败：' + e.message) }
}
async function stopJob() {
  try { await api('/stop'); toast('已停止'); log('stop') } catch (e) { toast('失败：' + e.message) }
  setTimeout(listFiles, 1500)
}
async function transcode() {
  try {
    const r = await api('/transcode')
    $('aviInfo').textContent = '转码中…'
    toast('板端转码中（无损重打包）')
    log('transcode -> ' + r.out)
  } catch (e) { toast('失败：' + e.message) }
}
async function transcodePerm() {
  const name = prompt('永久 AVI 名（存到 /PERM/<名>.avi）', 'clip_' + new Date().toISOString().slice(11, 19).replace(/:/g, ''))
  if (!name) return
  try {
    const r = await api('/transcode', { save: 1, name: name })
    $('aviInfo').textContent = '转码中…'
    toast('转码中（存永久）')
    log('transcode -> ' + r.out)
  } catch (e) { toast('失败：' + e.message) }
}
async function sensor(p) {
  try { const r = await api('/sensor', { preset: p }); toast('传感器 ' + r.sensor); log('sensor ' + r.sensor) } catch (e) { toast('失败：' + e.message) }
}
async function setCfg() {
  try {
    const r = await api('/config', { speed: $('spd').value, accel: $('acc').value })
    toast('speed ' + r.speed + ' / accel ' + r.accel); log('config ' + r.speed + '/' + r.accel)
  } catch (e) { toast('失败：' + e.message) }
}

async function listFiles() {
  try {
    const r = await api('/files')
    const tb = $('files').querySelector('tbody')
    tb.innerHTML = ''
    const files = (r.files || []).sort(function (a, b) { return a.name.localeCompare(b.name) })
    $('fileCount').textContent = files.length + ' 个'
    files.forEach(function (f) {
      const tr = document.createElement('tr')
      tr.innerHTML = '<td><code>' + f.name + '</code></td><td class="n">' + (f.size / 1024).toFixed(0) + ' KB</td>'
      const td = document.createElement('td')
      td.style.textAlign = 'right'
      const a = document.createElement('a')
      a.className = 'btn small'
      a.href = '/download?f=' + encodeURIComponent(f.name)
      a.download = f.name.split('/').pop()
      a.textContent = '下载'
      const del = document.createElement('button')
      del.textContent = '删除'; del.className = 'danger small'; del.dataset.keep = '1'
      del.style.padding = '3px 8px'; del.style.fontSize = '12px'; del.style.marginLeft = '6px'
      del.onclick = async function () {
        if (!confirm('删除 ' + f.name + '？')) return
        try { await apiWait('/delete', { f: f.name }); log('delete ' + f.name); listFiles() } catch (e) { toast('失败：' + e.message) }
      }
      td.appendChild(a); td.appendChild(del)
      tr.appendChild(td)
      tb.appendChild(tr)
    })
  } catch (e) { toast('列表失败：' + e.message) }
}

const API_LIST = ['GET /status', 'GET /capture?q=high|normal|fast[&save=1&name=]', 'GET /record?seconds=&q=[&save=1&name=]',
  'GET /audio?seconds=[&save=1&name=]', 'GET /scan[&save=1&name=]', 'GET /move?pitch=&yaw=[&speed=&accel=]',
  'GET /golevel · /level?pitch=&yaw= · /save', 'GET /sensor[?preset=auto|lowlight]', 'GET /config[?speed=&accel=&jerk=]',
  'GET /files', 'GET /download?f=/TMP/frame.jpg[&start=&len=]', 'GET /delete?f=', 'GET /stop', 'GET /reboot']
$('api').innerHTML = API_LIST.map(function (x) { return '<div><code>' + x + '</code></div>' }).join('')

// 扫描结束后自动铺九宫格
let wasScanning = false
let wasTranscoding = false
setInterval(async function () {
  if (!last) return
  const scanning = last.state === 'scanning'
  if (wasScanning && !scanning) {
    $('scanProg').textContent = '完成'
    const r = await api('/files').catch(function () { return { files: [] } })
    const perm = (r.files || []).filter(function (f) { return /^\/PERM\/.*_\d\.jpg$/.test(f.name) })
    if (perm.length >= 9) { renderGrid(perm.slice(0, 9).map(function (f) { return f.name })) }
    else renderGrid([1, 2, 3, 4, 5, 6, 7, 8, 9].map(function (n) { return '/TMP/scan' + n + '.jpg' }))
    listFiles()
    toast('扫描完成')
  }
  wasScanning = scanning
  const tc = last.state === 'transcoding'
  if (wasTranscoding && !tc) {
    $('aviInfo').textContent = '完成'
    listFiles()
    toast('AVI 已生成，可在文件列表下载')
  }
  wasTranscoding = tc
}, 900)

poll(); listFiles()
</script>
</html>
)WEBUI";
// ==== EMBEDDED-WEBUI-END ====

// ---------------------------------------------------------------- 开机
static bool wifiConnect() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(g_ssid, g_pass);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(300);
  if (WiFi.status() == WL_CONNECTED) {
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_bandwidth(WIFI_IF_STA, g_bw40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
    Serial.printf("WIFI OK %s rssi=%d\r\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
  }
  Serial.println("WIFI FAIL -> AP");
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
  g_ap_mode = true;
  return false;
}

// 开机只清 /TMP；/PERM 不动
static void purgeTmp() {
  if (!g_sd_ok) return;
  int n = 0;
  File root = SD.open(DIR_TMP);
  File f = root.openNextFile();
  while (f) {
    if (!f.isDirectory()) {
      String name = String(f.name());
      char full[64];
      if (name.startsWith("/")) snprintf(full, sizeof(full), "%s", name.c_str());
      else snprintf(full, sizeof(full), "%s/%s", DIR_TMP, name.c_str());
      f.close();
      SD.remove(full);
      n++;
      root = SD.open(DIR_TMP);
      f = root.openNextFile();
      continue;
    }
    f = root.openNextFile();
  }
  root.close();
  Serial.printf("TMP purged: %d files\n", n);
}

void setup() {
  Serial.begin(921600);
  Serial.setTxTimeoutMs(50);
  disableLoopWDT();
  disableCore0WDT();
  delay(100);
  Serial.printf("\n=== %s ===\n", FW_VER);

  loadPrefs();
  g_pca_ok = pcaBegin();

  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS_PIN);
  g_sd_ok = SD.begin(SD_CS_PIN, SPI, 40000000);
  if (!g_sd_ok) {
    SD.end(); delay(50);
    SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS_PIN);
    g_sd_ok = SD.begin(SD_CS_PIN, SPI, 20000000);
  }
  Serial.printf("SD: %d\n", g_sd_ok);
  if (g_sd_ok) {
    if (!SD.exists(DIR_TMP)) SD.mkdir(DIR_TMP);
    if (!SD.exists(DIR_PERM)) SD.mkdir(DIR_PERM);
    purgeTmp();
  }

  g_cam_ok = camBegin(g_presetIdx);
  Serial.printf("CAMERA: %d\n", g_cam_ok);
  g_mic_ok = micBegin();
  Serial.printf("MIC: %d\n", g_mic_ok);

  // 先把云台摆回平视（这是唯一会让两个舵机同时吃电流的时刻），再连 WiFi ——
  // 顺序反了的话，舵机启动的电流尖峰容易把正在关联的 WiFi 打断。
  if (gotoParallel(g_level[0], g_level[1])) {
    uint32_t t0 = millis();
    while (anyMoving() && millis() - t0 < 20000) { moveStep(); delay(5); }
  }
  delay(200);
  g_state = JOB_DONE;
  snprintf(g_msg, sizeof(g_msg), "at level pitch=%.1f yaw=%.1f", g_level[0], g_level[1]);
  Serial.println("LEVEL done");

  WiFi.macAddress(g_myMac);
  wifiConnect();
  g_lastConnectedMs = millis();

  server.on("/", []() { server.send_P(200, "text/html; charset=utf-8", PAGE); });
  server.on("/status", handleStatus);
  server.on("/capture", handleCapture);
  server.on("/record", handleRecord);
  server.on("/audio", handleAudio);
  server.on("/scan", handleScan);
  server.on("/bench", handleBench);
  server.on("/sdbench", handleSdBench);
  server.on("/upbench", HTTP_POST, handleUpBench);
  server.on("/sniff", handleSniff);
  server.on("/transcode", handleTranscode);
  server.on("/stop", handleStop);
  server.on("/move", handleMove);
  server.on("/golevel", handleGoLevel);
  server.on("/level", handleLevel);
  server.on("/save", handleSave);
  server.on("/sensor", handleSensor);
  server.on("/config", handleConfig);
  server.on("/files", handleFiles);
  server.on("/download", handleDownload);
  server.on("/delete", handleDelete);
  server.on("/wifi", handleWifiCfg);
  server.on("/wifi/info", handleWifiInfo);
  server.on("/wifi/reconnect", handleWifiReconnect);
  server.on("/wifi/ps", handleWifiPs);
  server.on("/wifi/tune", handleWifiTune);
  server.on("/reboot", []() { sendJson("{\"ok\":true}", 200); delay(200); ESP.restart(); });
  server.onNotFound([]() { sendErr(404, "unknown_endpoint"); });
  server.begin();
  Serial.printf("HTTP READY http://%s/ heap=%u\n", WiFi.localIP().toString().c_str(), (unsigned)ESP.getFreeHeap());
}

void loop() {
  server.handleClient();
  wifiStep();               // 掉线自愈
  if (g_state == JOB_RECORD) recordStep();
  else if (g_state == JOB_AUDIO) audioStep();
  else if (g_state == JOB_SCAN) scanStep();
  moveStep();
  delay(1);
}

// loopTask 默认 8KB 栈，所有 HTTP handler 都跑在这个任务里；给足一点。
// 注意：这个宏展开是**函数定义**，必须放在文件末尾（否则 Arduino 生成的自动原型会插到前面，编译报错）。
SET_LOOP_TASK_STACK_SIZE(16384);
