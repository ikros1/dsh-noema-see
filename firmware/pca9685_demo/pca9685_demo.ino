/*
 * pca9685_demo.ino -- XIAO ESP32S3(Sense) + PCA9685 舵机驱动，独立可编译的最小示例
 *
 * 关键点: 相机和 PCA9685 不抢引脚。
 *   相机(XIAO ESP32S3 Sense) 占用: XCLK=10 PCLK=13 Y2..Y9=15,17,18,16,14,12,11,48
 *                                  VSYNC=38 HREF=47 SCCB(SIOD/SIOC)=40/39
 *   I2C 用 D4/D5 = GPIO5/GPIO6 (这也是 XIAO 板的默认 SDA/SCL)，和相机完全不重叠。
 *   ⚠ 不要用 GPIO39/40 接 PCA9685 —— 那是相机自己的 SCCB 总线，被 esp32-camera 独占。
 *
 * 接线:
 *   XIAO D4 (GPIO5)  -> PCA9685 SDA
 *   XIAO D5 (GPIO6)  -> PCA9685 SCL
 *   XIAO 3V3         -> PCA9685 VCC   (⚠ 一定用 3.3V，否则板上上拉会把 SDA/SCL 拉到 5V)
 *   XIAO GND         -> PCA9685 GND
 *   外部 5~6V 电源   -> PCA9685 V+ (舵机电源)，并且和 XIAO 的 GND 共地
 *   舵机信号线       -> PCA9685 的 PWM0..PWM15
 *
 * 串口命令 (115200):
 *   SERVO <ch> <deg>     例如 SERVO 0 90
 *   SWEEP                PWM0 上 0->180->0 来回扫
 */

#include <Wire.h>

#define I2C_SDA_PIN 5      // D4
#define I2C_SCL_PIN 6      // D5
#define PCA_ADDR    0x40   // PCA9685 默认地址 (A0..A5 全接地)

static void pcaWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(PCA_ADDR);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

static bool pcaBegin(uint16_t hz) {
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, 400000);

  Wire.beginTransmission(PCA_ADDR);
  if (Wire.endTransmission() != 0) return false;      // 0x40 不应答

  pcaWrite(0x00, 0x10);                               // MODE1 = sleep
  uint8_t prescale = (uint8_t)(25000000.0 / (4096.0 * hz) - 0.5);  // 50Hz -> 121
  pcaWrite(0xFE, prescale);                           // PRESCALE
  pcaWrite(0x00, 0x20);                               // 唤醒 + RESTART
  delay(5);
  pcaWrite(0x00, 0xA0);                               // AI(自增) + RESTART
  pcaWrite(0xFD, 0x10);                               // MODE2 = totem-pole
  Wire.beginTransmission(PCA_ADDR);                   // 全部通道归零
  Wire.write(0xFA); Wire.write(0); Wire.write(0); Wire.write(0); Wire.write(0x10);
  Wire.endTransmission();
  return true;
}

// 角度 0..180 -> 脉冲 500..2500us -> 0..4095 (20ms 周期)
static void servoSet(uint8_t ch, float deg) {
  if (ch > 15) ch = 15;
  if (deg < 0) deg = 0;
  if (deg > 180) deg = 180;
  uint16_t us  = (uint16_t)(500.0f + deg * (2000.0f / 180.0f));
  uint16_t off = (uint16_t)(((uint32_t)us * 4096UL) / 20000UL);
  if (off > 4095) off = 4095;

  uint8_t base = (uint8_t)(0x06 + 4 * ch);            // LED0_ON_L + 4*ch
  Wire.beginTransmission(PCA_ADDR);
  Wire.write(base);
  Wire.write((uint8_t)0);  Wire.write((uint8_t)0);     // ON  = 0
  Wire.write((uint8_t)(off & 0xFF));                   // OFF_L
  Wire.write((uint8_t)(off >> 8));                     // OFF_H
  Wire.endTransmission();
}

void setup() {
  Serial.begin(115200);
  delay(300);
  if (pcaBegin(50)) {
    Serial.println("PCA9685 OK @0x40 (50Hz)");
  } else {
    Serial.println("PCA9685 NOT FOUND @0x40 -- 检查 SDA/SCL/VCC/GND");
  }
  Serial.println("命令: SERVO <ch 0-15> <deg 0-180> | SWEEP");
  servoSet(0, 90);
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      line.trim();
      String up = line;
      up.toUpperCase();
      if (up.startsWith("SERVO ")) {
        int sp = up.indexOf(' ', 6);
        if (sp < 0) { Serial.println("ERR use: SERVO <ch> <deg>"); }
        else {
          int ch = up.substring(6, sp).toInt();
          float d = up.substring(sp + 1).toFloat();
          servoSet((uint8_t)ch, d);
          Serial.printf("OK ch=%d deg=%.0f\r\n", ch, d);
        }
      } else if (up == "SWEEP") {
        for (int d = 0; d <= 180; d += 15) { servoSet(0, d); delay(150); }
        for (int d = 180; d >= 0; d -= 15) { servoSet(0, d); delay(150); }
        Serial.println("OK sweep done");
      } else if (up.length()) {
        Serial.println("ERR unknown (SERVO <ch> <deg> | SWEEP)");
      }
      line = "";
    } else if (line.length() < 64) {
      line += c;
    }
  }
}
