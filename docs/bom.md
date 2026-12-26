# 零件清单（BOM）

> 对应 `dsh-noema-see` 的双轴云台（XIAO ESP32S3 Sense + OV2640 + PCA9685）。
> 价格、库存以链接实时页面为准；这里记的是型号、数量和选型。
> 带链接的是 7 个采购链接；舵机、microSD、线材、紧固件和打印件不在其中。

## 电子与机电

| 零件 | 型号 / 规格 | 数量 | 说明 | 链接 |
|---|---|---|---|---|
| 主控 | Seeed Studio **XIAO ESP32S3 Sense**（含 OV2640 摄像头、PDM 麦克风、microSD 槽） | 1 | 下单选 **SENSE**；C3/C5 不是这套板子 | [商品][l-xiao] |
| 舵机驱动 | **PCA9685** 16 路 12-bit PWM 舵机驱动板，I2C | 1 | 两路：俯仰 / 偏航 | [商品][l-pca] |
| 舵机 | **MG90S** 9g 金属齿 | 2 | 俯仰 + 偏航；样机实拍是 MG90S；7 个链接未含 | 自备 |
| 轴承 | **61805-ZZ（铁盖）**，25×37×7 mm | 2 | 俯仰筒、底座各一颗（两侧座孔都是 Ø37×7）；截图这一单是 1 个，整机按 2 个备料 | [商品][l-bearing] |
| 电池 | **102025** 3.7 V 500 mAh 软包锂电，带保护板、带线 | 1 | 下单选「102025-500毫安 带线带保护板」 | [商品][l-battery] |
| 充放电模块 | **2 A 5 V 充放一体**（3.7/4.2 V 锂电充电 + 5 V 升压 + 保护） | 1 | 与 500 mAh 电池配套；SKU 见链接 | [商品][l-charge] |
| 风扇 | **AS02006L5 / 2006**，20×20×6 mm，5 V，9 叶，3 线 | 1 | 散热；7 个 STL 里没有风扇固定位 | [商品][l-fan] |
| 散热片 | **TO-3P / TO-247**，23.5×16×25 mm，双针黑色，5 个/包 | 1 包 | 按需贴；导热胶/硅脂另备 | [商品][l-sink] |

## 结构件、存储与线材

| 类别 | 项目 | 规格 | 数量 | 说明 |
|---|---|---|---|---|
| 结构 | 打印件 | [`stl/`](../stl/) 的 7 个 STL | 1 套 | 自己打印或外发；装配对照 [show.jpg](show.jpg)。电池、风扇、散热片没有专门的固定位 |
| 存储 | microSD 卡 | 32 GB（实测可用；按需选更大） | 1 | `/TMP` 与 `/PERM` 都在卡上；没卡拍不了/存不了 |
| 连接 | I2C 线 | 4P：3.3 V / GND / SDA / SCL | 1 组 | XIAO（D4/D5 = GPIO5/6）↔ PCA9685 |
| 连接 | 电源/舵机线 | 5 V 舵机电源、风扇电源、电池线 | 若干 | 按实际插接/焊接；电池的线是自带的 |
| 连接 | USB-C 数据线 | 供电 + 烧录 | 1 | 自备 |
| 固定 | 螺丝/螺母 | 按装配孔位 | 若干 | 7 个链接未含 |
| 散热 | 导热胶 / 硅脂 | — | 若干 | 贴散热片用 |

## 电源上的三个坑

1. **XIAO 的 `5V` 引脚是 USB VBUS**：用电池（BAT 焊盘）供电时这一路没有电压；反过来，把外部 5 V 灌进这个引脚会和 USB 打架。给舵机/风扇的 5 V 从充放模块取，别从 XIAO 的 5 V 引脚取。见 [cable-plan.md](cable-plan.md) §3。
2. **PCA9685 的 `VCC` 与 `V+` 是两路**：`V+` 给舵机 5~6 V；`VCC` / I2C 逻辑按 XIAO 的 3.3 V 接，别把 I2C 上拉到 5 V。
3. **舵机峰值**：两颗 MG90S 峰值合计约 2 A（5 V）。2 A 升压模块 + 500 mAh 电芯要实测 5 V 轨的压降和电芯放电能力；带不动就限制同时动作，或换更高倍率/容量的电芯。最坏情况是两颗舵机同时堵转。

## 规格截图

| 电池 | 轴承 |
|---|---|
| ![电池 102025 500mAh](bom_battery.png) | ![轴承 61805-ZZ](bom_bearing.png) |
| **XIAO ESP32S3 Sense** | **2006 5V 风扇** |
| ![XIAO ESP32S3 Sense](bom_xiao.png) | ![2006 5V 风扇](bom_fan.png) |

*电池：102025-500毫安 带线带保护板；轴承：61805-ZZ（铁盖），截图这一单是 1 个；XIAO：ESP32S3 SENSE；风扇：9 叶 3 线。*

[l-xiao]: https://item.taobao.com/item.htm?id=607624979977
[l-pca]: https://detail.tmall.com/item.htm?id=597498156699&skuId=5167807146010
[l-bearing]: https://item.taobao.com/item.htm?id=639139927550
[l-battery]: https://item.taobao.com/item.htm?id=1092436562148
[l-charge]: https://item.taobao.com/item.htm?id=790284624858&skuId=5561031606947
[l-fan]: https://item.taobao.com/item.htm?id=622009181052
[l-sink]: https://item.taobao.com/item.htm?id=549979267868
