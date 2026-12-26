/*
 * can_demo.ino -- XIAO ESP32S3 走 CAN (TWAI, CAN 2.0B)，经 SN65HVD230 收发器
 *
 * 能不能走 CAN？能。ESP32-S3 内置 1 路 TWAI 控制器（CAN 2.0B，最高 1 Mbps），
 * Arduino core 里直接可用 ESP-IDF 的 driver/twai.h。
 * 但 TWAI 只输出逻辑电平 TX/RX，**必须外接 CAN 收发器**：
 *   SN65HVD230 / TJA1051T/3 (3.3V) 或 MCP2551 (5V, 需电平注意)
 *
 * 接线（收发器用 SN65HVD230，3.3V 供电）:
 *   XIAO GPIO4 (D3)  -> SN65HVD230 D   (TXD, ESP 发)
 *   XIAO GPIO5 (D4)  -> SN65HVD230 R   (RXD, ESP 收)   ← 注意: 这里占用了 I2C 的 D4，
 *                                                        实际用请挑没被 I2C 占的脚，见下
 *   3V3              -> VCC
 *   GND              -> GND
 *   CANH / CANL      -> 双绞线（RJ45 里挑一对），两端各 120 Ω 终端电阻
 *
 * 本示例默认用 GPIO7 (TX) / GPIO8 (RX) —— 和 SPI 的 SCK/MISO 同脚，
 * 二选一；若要用 I2C，可换 GPIO3/GPIO4 或 GPIO43/44。
 *
 * 串口命令 (115200):
 *   SEND <id> <data>    发送标准帧，data 为 hex 字节，如 SEND 123 1122334455667788
 *   LISTEN              打印收到的帧（默认一直打印）
 */

#include "driver/twai.h"

#define CAN_TX_GPIO 7
#define CAN_RX_GPIO 8

static bool g_can_ok = false;

static bool canBegin(uint32_t kbps) {
  twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT((gpio_num_t)CAN_TX_GPIO, (gpio_num_t)CAN_RX_GPIO, TWAI_MODE_NORMAL);
  twai_timing_config_t  t;
  switch (kbps) {
    case 125: t = TWAI_TIMING_CONFIG_125KBITS();  break;
    case 250: t = TWAI_TIMING_CONFIG_250KBITS();  break;
    case 500: t = TWAI_TIMING_CONFIG_500KBITS();  break;
    case 1000:t = TWAI_TIMING_CONFIG_1MBITS();    break;
    default:  t = TWAI_TIMING_CONFIG_500KBITS();  break;
  }
  twai_filter_config_t  f = TWAI_FILTER_CONFIG_ACCEPT_ALL();

  if (twai_driver_install(&g, &t, &f) != ESP_OK) { return false; }
  if (twai_start() != ESP_OK) { twai_driver_uninstall(); return false; }
  return true;
}

static void canSend(uint32_t id, const uint8_t *data, uint8_t len) {
  twai_message_t msg = {};
  msg.identifier = id;
  msg.data_length_code = len;
  msg.extd = 0;
  msg.rtr = 0;
  for (int i = 0; i < len && i < 8; i++) msg.data[i] = data[i];
  esp_err_t r = twai_transmit(&msg, pdMS_TO_TICKS(100));
  Serial.printf("TX id=0x%03X len=%d -> %s\r\n", id, len, (r == ESP_OK) ? "OK" : "FAIL(总线无 ACK? 检查接线/终端电阻)");
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("=== XIAO ESP32S3 TWAI/CAN demo ===");

  g_can_ok = canBegin(500);
  if (g_can_ok) {
    Serial.printf("CAN 500 kbps OK  TX=GPIO%d RX=GPIO%d\r\n", CAN_TX_GPIO, CAN_RX_GPIO);
  } else {
    Serial.println("CAN init FAILED");
  }
  Serial.println("命令: SEND <id 十六进制> <数据十六进制, 如 1122334455667788>");
}

void loop() {
  // 收
  if (g_can_ok) {
    twai_message_t rx;
    if (twai_receive(&rx, 0) == ESP_OK) {
      Serial.printf("RX id=0x%03X len=%d data=", rx.identifier, rx.data_length_code);
      for (int i = 0; i < rx.data_length_code; i++) Serial.printf("%02X", rx.data[i]);
      Serial.println();
    }
    // 总线状态告警
    static uint32_t lastCheck = 0;
    if (millis() - lastCheck > 5000) {
      lastCheck = millis();
      twai_status_info_t st;
      if (twai_get_status_info(&st) == ESP_OK && st.state != TWAI_STATE_RUNNING) {
        Serial.printf("CAN state=%d (0=STOPPED 1=RUNNING 2=BUS_OFF 3=RECOVERING)\r\n", st.state);
        if (st.state == TWAI_STATE_BUS_OFF) { twai_initiate_recovery(); }
      }
    }
  }

  // 命令
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      line.trim();
      String up = line;
      up.toUpperCase();
      if (up.startsWith("SEND ")) {
        int sp = up.indexOf(' ', 5);
        if (sp < 0) { Serial.println("ERR use: SEND <id> <hexdata>"); }
        else {
          uint32_t id = strtoul(up.substring(5, sp).c_str(), nullptr, 16);
          String hexs = up.substring(sp + 1);
          uint8_t d[8]; uint8_t n = 0;
          for (uint8_t i = 0; i + 1 < hexs.length() && n < 8; i += 2) {
            d[n++] = (uint8_t)strtoul(hexs.substring(i, i + 2).c_str(), nullptr, 16);
          }
          if (g_can_ok) canSend(id, d, n); else Serial.println("ERR CAN 未初始化");
        }
      } else if (up.length()) {
        Serial.println("ERR unknown (SEND <id> <hex>)");
      }
      line = "";
    } else if (line.length() < 64) {
      line += c;
    }
  }
  delay(2);
}
