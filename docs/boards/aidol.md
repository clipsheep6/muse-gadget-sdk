# 板档：PDTECH AIDOL badge（aidol-p4）

硬件平台：PDTECH AIDOL 圆屏徽章（公开在售硬件）。板支持由本 fork 自有实现。
上游风格板档（英文，公开硬件规格）：[`esp32/devices/aidol-p4.md`](../../esp32/devices/aidol-p4.md)。
产品行为权威：[../PRD.md](../PRD.md)/[../SPEC.md](../SPEC.md)；架构位置：[../DESIGN.md](../DESIGN.md)。

## 硬件（公开规格）
- **SoC**：ESP32-P4 v1.3（**运行 360MHz**——400MHz 时钟初始化在该修订失败；「P4 400MHz」是芯片标称），768KB HP SRAM + 32MB 封装内 PSRAM（200MHz）+ 32MB flash。
- **射频**：ESP32-C6 伴片，Wi-Fi/BLE 经 ESP-Hosted SDIO slot1 4-bit 40MHz（复位 GPIO54）；host 2.12.13 ↔ slave 2.12.8 握手已验证。
- **屏幕**：1.8″ 360×360 圆形屏（BOE 面板），JD9855 控制器，单 lane MIPI-DSI 300Mbps + DPI 15MHz，RGB565；RST GPIO24，背光 LEDC PWM GPIO26（10bit/5kHz）；`round=true`、`oled=false`（固件按非 OLED 处理：背光调光、黑不是真黑，防烧屏策略不生效）。
- **触摸**：CST816S，独立 I2C（SDA29/SCL30，INT28，RST27），单点。
- **音频**：ES7210 四通道麦 ADC + ES8311 DAC + NS4150B 功放（PA GPIO21）；音频 I2C SDA7/SCL8；I2S MCLK13/WS10/BCLK12/DIN11/DOUT9；TDM 槽序 MIC1/MIC3/MIC2/MIC4，**MIC3 = 功放前电回采**。
- **电源**：CW2015 电量计 @0x62（LP_I2C0 SDA2/SCL3，仅电压/SOC）；TP4057 独立线性充电芯片（**无 CHRG/VBUS 线接 P4**）；双 TLV62569 DCDC；EC190707 电源锁存（硬件长按开关机，软件读不到）。
- **马达**：GPIO46 → SS8050 低边开关 → 币式振动马达（active high，boot 下拉保持关；开/关两态）。
- **按键**：唯一软件可读键 BOOT GPIO47（mode 键）；屏幕另有麦克风触摸图标（`touch_talk`）。
- **TF**：SDMMC slot0 四线（CLK43/CMD44/D0–D3=39–42），与 hosted slot1 不冲突；未挂载。
- **USB**：USB-C → CH340X USB-UART 桥 → P4 UART0（GPIO37/38）；RTS/DTR 自动复位进下载模式；典型 /dev/ttyUSB0。
- **没有**：IMU、RTC、摄像头、光线传感器。无 secure boot/flash encryption/anti-rollback 锁（mask ROM 可恢复，不会硬砖）。

## 产品接线状态（现行）
- 显示：LVGL 直画 PSRAM 双帧缓冲，DPI 直扫（DOUBLE_DIRECT，无拷贝无撕裂，不占内部 DMA 弹跳缓冲）；出厂默认亮度 50%（LCD 背光观感刺眼）；护眼暖色滑条两板通用；**无 panel_sleep/display_pause 钩子**（灭屏=背光 0，LVGL 继续跑，无浅睡 → 闪帧反馈不可用，兜底梯落音频/文字/振动）。
- 音频：共用 `s3_216_afe.c`（引脚经 `aidol_audio.h` 重映射）；MIC3 AEC ready 已上机，27dB 增益起点待复测；无配网期延迟（P4 内部 RAM 宽裕）。
- 电源：`aidol_power.c` **gauge_init 已实现**（唤醒 → 64 字节 BATINFO profile → quick-start；上电休眠未初始化是此前读零根因；宿主测试覆盖，**上机复验待做**）；读失败限频告警 + 状态栏中性空轮廓显未知；低电预检 ≤3300mV → 深睡 120s 定时复检（≥3600mV 才起，RTC 看门狗监督）；`power_off`=安全停服+深睡（非真关机）；**充电保护不可行**（TP4057 自主充满，`charge_enable=NULL`，设置整行隐藏）；无充电指示/插电检测。
- 马达：`buzz` 钩子已接线（GPIO46，开/关）。
- 按键：BOOT47=主交互（未配网长按 1.5s 进配网；已配网长按=说话）；设置/重新配网走控制栏；SAFE 键=BOOT47。
- 互联：BLE 经 hosted VHCI（控制器在 C6，不做 mem_release）；hosted SDIO mempool 入 PSRAM；DMA reserve 推迟到 app_main（P4 rev<v3 早期堆时序）。
- 头像：内嵌土豆包（files 分区未初始化；初始化后可复用 216 file-motion 配方）。
- bring-up 已完成（全链路 0 panic）；**bring-up ≠ 配网完成**——配网/通话/AEC 标定/低电/CW2015 复验属剩余待办（[../SPEC.md](../SPEC.md) §12）。

## 构建 / 刷机
```sh
cd esp32
tools/muse/board.sh build aidol-p4            # esp32p4，overlay devices/sdkconfig.muse-aidol-p4
tools/muse/board.sh build aidol-p4-localtest  # 离线测试台变体
tools/muse/board.sh flash aidol-p4 PORT       # 人批准 + 备份门控 + token 镜像校验
```
- 整包刷写（bootloader 0x2000 / partition 0x10000 / ota_data 0x1d000 / app 0x20000）；整片备份 32MiB 刷前核对。
- CH340 被动抓日志须强制 run-state（DTR/RTS 不复位），否则芯片被按在复位/bootloader。
- 分区：双 8MiB OTA 槽 + files 4MiB + apps 2MiB（`partitions_aidol_p4.csv`）；裕板（release ≈47.71% 槽，参考值以门禁输出为准）。

## 已知限制
充电态/插电不可读（硬件无线）；软件不能真关机（深睡语义）；无 RTC（断电丢时间，NTP 重校）；灭屏无闪帧/浅睡；单键无双键组合；灭屏调音量只能语音命令（需联网，第二期）。