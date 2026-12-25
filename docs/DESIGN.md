# DESIGN — 架构总览：共享产品核 × 板级 BSP（216 / AIDOL）

**DRAFT v1.0.1（待机主定稿）** · 统一固件，单工程双板 · 需求见 [PRD.md](PRD.md)，实现规格见 [SPEC.md](SPEC.md)。

本页是「共享产品逻辑与板级驱动如何分层、每个子域两板各做什么、硬件差异如何进入产品体验」的总览。

> 名词约定（只消歧）：**BSP** = 板级支持包（`boards/` 下每板一个驱动文件）；**AEC** = 声学回声消除；**AFE** = 音频前端；**PTT** = 按住说话；**TTS** = 文字转语音；**DMA** = 外设直接内存访问（ESP32-S3 上 I2S/显示的 DMA 缓冲必须放芯片内部 RAM）；**PMU** = 电源管理芯片；**NVS** = 键值设置存储；**RTC** = 断电保时时钟；**MAVPK01** = 本项目头像短片包格式。

---

## 1. 分层与 `muse_board_t` 钩子缝（seam）

**一个工程、两块板、一份产品逻辑。** `tools/muse/board.sh build s3-216|aidol-p4` 选板：Kconfig `CONFIG_MUSE_BOARD_*` 选板文件，`devices/sdkconfig.muse-<profile>` 叠板级配置；共享核心代码两板逐字节一致。

分层（自上而下）：

```
Home Link app_main（main/app.c：射频/配网/SAFE/boot guard）
  └─ muse_app_run(muse_board_get())          ← 板文件唯一入口
       └─ 共享产品核 components/muse/
            交互/按键角色/反馈/显示状态机/TTS 策略/语音循环/
            通话/头像/设置/控制栏/状态栏/时钟/恢复 UX
              └─ muse_board_t 钩子（boards/board_*.c 填表）
                   216: board_waveshare_s3_216.c
                   AIDOL: board_aidol_p4.c（+ aidol_power.c / aidol_audio.h）
```

**`muse_board_t`（`components/muse/muse_board.h`）是唯一的板级缝**。头文件注释明示：「Everything above this line (UI, voice loop, settings, Muse chat) is shared」。它由两类成员构成：

- **能力/几何数据位**（共享逻辑读它做自适应与能力门控）：`width/height/round/corner_px/oled/touch/touch_talk/diagonal_in/panel_w_mm/avatar_px/frame_ms`；按键名与图标位置；`charged`（充电判定来源）、`battery_shutdown_mv`、`mic_slot`、`i2s_dma_desc/frames`、`speaker_boost_db10/speaker_speech_chain` 等。
- **回调钩子**（板级实现，NULL = 该能力不存在，共享逻辑必须优雅降级）：
  - 初始化与 SAFE：`init / safe_init / safe_key / safe_display_off`；
  - 显示：`display_start / display_lock / set_brightness / panel_sleep / display_pause / set_rotation / draw_frame / draw_windows`；
  - 音频：`audio_init / mic_init / mic_power / mic_read / set_mic_gain / audio_power / codec_power / echo_cancelled`；
  - 输入：`poll_buttons / wait_buttons / poll_capacitive_touch`；
  - 电源与时钟：`read_power / rtc_read / rtc_write / power_off / charge_enable / early_power / early_power_off / power_on_timer`（`charge_enable` = 充电器使能开关，NULL = 无软件控充能力，充电保护设置隐藏）；
  - 触觉：`buzz`（NULL = 无马达）。

三条关键缝的产品意义：

1. **`echo_cancelled()`**：板级 AEC 就绪即返回 true，共享语音循环自动开全双工 + 语音插话（barge-in），共享核不改（上游 #792 缝，两板经 `s3_216_afe.c` 置位）。
2. **`safe_key()`**：SAFE 恢复模式不跑 `init`，用裸 GPIO 读这个键；两板各映射到自己唯一可靠的物理键（216 KEY3 / AIDOL BOOT47）。
3. **`charged` + `early_power`**：决定「充电时保持亮屏」设置是否出现、低电/充电暗屏逻辑是否可用——硬件差异被能力门控的典型例（见 §12）。

## 2. 共享 vs BSP 矩阵（模块级）

| 子域 | 共享产品逻辑（两板同一份） | 216 BSP | AIDOL BSP |
|---|---|---|---|
| 电源/充电 | `muse_battery*.c`、`muse_charge_dark*.c`、`muse_charged.c`、`muse_charge_limit.c`（充电上限状态机，纯 C）、状态栏电池位 | `muse_pmu.c`（AXP2101）：USB/充电/电量/软关机/PWR 键锁存/charge-dark/`charge_enable`（REG18[1] 充电使能） | `aidol_power.c`（CW2015 电量计，LP I2C，含 gauge_init）：仅电压/百分比；低电预检+深睡（RTC 看门狗监督）；`charge_enable=NULL`（TP4057 自主充电） |
| 显示 | `muse_display_fsm.c`（亮度/灭屏/防烧屏策略）、`muse_ui.c` 布局、`muse_lcd_touch_read.c` | CO5300 QSPI AMOLED + `muse_lcd_bands.c` 内部 DMA 条带、CST9220 触摸、SLPIN/触摸深睡/浅睡 | JD9855 MIPI-DSI 圆屏 + PSRAM 双帧缓冲直扫、LEDC 背光、CST816S 触摸 |
| 音频/AEC | `muse_audio.c`（开闭/音量/增益/DMA 预算守卫）、`muse_audio_dma.c`、`muse_voice.c` 语音循环 | **共享前端 `s3_216_afe.c`**（名字带 216，实为两板共用）+ BSP 双麦退路 + 配网期延迟开音频 | 同一 `s3_216_afe.c`（引脚经 `aidol_audio.h` 重映射）+ 自建 ES8311/ES7210 标准立体声退路 |
| 存储/文件系统 | `main/avatar_files.c`（LittleFS 挂载/防误格式化）、`main/owner_data.c`（换主擦除）、NVS 设置 | `partitions_muse.csv`（16MB，双 4M OTA 槽）；files 分区已初始化；TF 1-bit 未用 | `partitions_aidol_p4.csv`（32MB，双 8M OTA 槽）；files 未初始化；TF 4-bit 未用 |
| 内存预算 | `tools/check_flash_size.py` / `check_memory_budget.py` / `check_ram_budget.py` 四道构建门 + `muse_audio_dma_probe` 运行期探针 + token 镜像校验/尺寸趋势 | 512K SRAM / 8MB PSRAM；栈入 PSRAM、lazy-BLE、helper 栈入 PSRAM | 768K HP SRAM / 32MB PSRAM；同样开栈入 PSRAM；hosted 内存池入 PSRAM |
| 互联 | Home Link（`main/app.c`）配网/会话、`muse_wifi.c`、`muse_ble*.c`、SAFE 的 BLE 恢复 | S3 原生 Wi-Fi + BLE（NimBLE）；BLE 仅配网，配网后释放 | P4 无射频 → ESP32-C6 经 ESP-Hosted SDIO；BLE 走 hosted VHCI，控制器在 C6 |
| AI/语音 | `muse_voice.c`（PTT/回合）、`muse_chat_session.cpp`、`muse_voice_call.cpp`（Mode A 实时通话）、`muse_aec_cal.c`（标定台） | MIC3 硬件回采 + esp_aec 直连；L2 软件 AEC 退路（未定标） | 同左前端；27dB 增益起点待复测；P4 算力余量大 |
| TTS | `muse_tts_policy.c`（模式/服务商注册表≤4/音色目录/首次告知门/**键控鉴权 + 3 次失败自动切备用**）、`muse_tts_key.c`（NVS 凭据）、`muse_tts_edge.c` + `muse_tts_azure.c`（编译门控默认关） | 完全共享（无板级分支） | 完全共享 |
| 头像/UI | `muse_avatar_motion.c`（tinyh264 软解）、`muse_avatar_pack.c`、`muse_ui.c`、`muse_settings_product.c`（5 分组）、`muse_control_ui.c`、`muse_status_bar.c`/`muse_wifi_icon.h`、`muse_key_roles.c`、`muse_feedback.c`、`muse_clock.c` | file-motion：头像包放 `/files/potato_pack.dat`；`corner_px=40` 圆角方屏几何 | 内嵌头像包（files 未初始化）；`round=true` 圆屏弦宽几何；`touch_talk=true` 屏上麦克风 |

---

## 3. 电源 / 充电

**共享设计**：`muse_battery.h` 低电策略（电池电压连续多次低于 `battery_shutdown_mv` → 干净关机防棕断）；`muse_charge_dark`（低电插电先暗屏充电、到阈值再开机）；`muse_charged.h`「充电时保持亮屏」设置按 `muse_board_t.charged` 三态门控（DONE=充电器有终止信号 / PERCENT=按百分比近似 / NONE=隐藏该设置）；`muse_charge_limit.c` 充电上限状态机（下）；状态栏电池图标与低电警告。

**充电保护（PRD FR-07，仅 216，已实现）**：共享纯 C 状态机 `muse_charge_limit.c`（回差 5% / 连续 3 次读数确认 / 120s 最小切换间隔 / 读数未知连续 5 次失效安全回正常充满 / 芯片自报充满立即停充兜底 / 中途调档立即生效、调低不强制放电），挂在输入任务现成 2s/10s 电源读数路径，无新任务；执行器是板钩子 `muse_board_t.charge_enable`——216 = `muse_pmu_charge_enable`（AXP2101 REG18[1] 读-改-写 + 读回校验，**只动使能位，绝不写充电电流/电压/终止参数**），AIDOL NULL → 设置隐藏。默认 90% 保护开，档位 80/85/90/100%；设置在系统组「电池与充电」子页（NVS `chg_prot`/`chg_limit`）。**验证现状**：状态机宿主测试 9/9 + PMU 驱动宿主测试 10/10 + 无电池失效安全已上机确认；**带电池充电安全台架延后**（216 当前无电池），未做不宣称通过。设计见 [design/charge-protection.md](design/charge-protection.md)、实现细节 [SPEC.md](SPEC.md) §7.4。

**216 BSP**（AXP2101 PMU，I2C 0x34，`muse_pmu.c`）：
- USB/VBUS 检测、充电状态、电量百分比、软关机全可用；`charged = MUSE_CHARGED_DONE`（充电器终止信号）。
- `early_power`：app_main 早期读 PMU（USB 是否在、是否 USB 唤醒、电池 mV），支撑 charge-dark；`battery_shutdown_mv = 3300`，USB 冷启动恢复阈值 3600 mV。
- PWR 键只到 PMU：键边沿经 I2C 锁存轮询（20ms）上报 POWER；按住期间固件关掉 PMU 长按关机（互锁），硬件 16s 长按关机仍归 PMU。
- 仅 DCDC1/ALDO1 两轨有用，其余关掉；PMU 失败则降级「无电池状态」继续跑。

**AIDOL BSP**（`aidol_power.c`，CW2015 电量计 @0x62，LP I2C SDA2/SCL3）：
- **只有电压/百分比**。**VBUS/充电状态没有接到 P4** → `charged` 缺省 NONE：「充电时保持亮屏」设置隐藏，无充电指示、无插电检测。
- **gauge_init 已实现**：电量计上电休眠、未写电池 profile 时 VCELL/SOC 读零（此前「运行期读零」的根因）；初始化 = 唤醒 → 写 64 字节 BATINFO profile → quick-start，宿主测试覆盖。**上机复验待做**；读失败仍有限频 `ESP_LOGW`，状态栏以中性灰空电池轮廓如实显未知。
- **充电不可控**：TP4057 独立线性充电芯片，无使能线接 P4，插电自主充满 → `charge_enable=NULL`，充电保护设置整行隐藏。
- 低电路径不同：`aidol_power_preflight()` 开机采样 3 次，≤3300 mV → 深睡 120s 定时醒来复测（≥3600 mV 才继续启动，**RTC 看门狗监督复检**）；`power_off` = 深睡（真正断电靠 EC190707 硬件电源键，软件够不到）。
- 无 `early_power`/charge-dark（无 USB 感知，做不了）。
- I2C 分配：codec=I2C0（7/8）、触摸=I2C1（29/30）、CW2015=LP_I2C0（2/3），三控制器各司其职避免总线冲突。

**开放项**：216 低电关机/充电恢复/防重启循环实机验收未做；216 充电保护带电池台架延后；AIDOL 低电阈值实机验证未做；AIDOL CW2015 gauge_init 上机复验待做；AIDOL「充电中」体验缺失是硬件限制（见 §12）。
细节：[boards/216.md](boards/216.md)、[boards/aidol.md](boards/aidol.md)。

## 4. 显示

**共享设计**：`muse_display_fsm.c`——出厂亮度按板（216 70%；AIDOL 50%，板文件经 `muse_settings_set_brightness_default` 覆写，SPEC §6.2）、闲置降亮（用户亮度的 50%，待标定）、静态 UI 像素位移（2px/180s，防烧屏，**仅 `oled=true` 的板生效**）、超时灭屏、显式升级 L2；`muse_ui.c` 一套 LVGL 布局按 `round/corner_px/width/height` 自适应（圆屏弦宽安全区、圆角方屏内缩）。**护眼暖色滑条已落地**（两板通用）：显示组 0–100 连续滑条，LVGL 系统层一片琥珀色（0xFFB46B）全屏覆盖、不透明度 0→约 18%，统一暖化 UI 与头像（含设置本身）；单层混合无逐像素 CPU；拖动即时生效、松手落盘（NVS `eye_care`）。**降级模式 LVGL 跨任务锁已硬化**（非 LVGL 任务访问 LVGL 一律拿显示锁）。

**216 BSP**（CO5300 480×480 QSPI AMOLED + CST9220 触摸）：
- 不用 BSP 的 PSRAM 绘制缓冲（每次 flush 要 46KB 内部 DMA 弹跳缓冲，Wi-Fi/BLE 起来后拿不到），改 `muse_lcd_bands.c` 两条固定 7.5KiB 内部 DMA 条带（8 行/块）；刷新窗口偶数对齐（CO5300 约束）。
- 亮度走面板 0x51 命令；`panel_sleep` = SLPIN/SLPOUT（AMOLED 自保持最后一帧 → 灭屏闪帧反馈可行）；`display_pause` 停 LVGL + 触摸深睡，电池下 CPU 浅睡（`CONFIG_PM_ENABLE` + tickless）。
- `oled=true` → 深色主题默认 + 防烧屏策略生效；`corner_px=40`（保守值，**待标定**）。
- SAFE 暗屏：面板复位脚拉低（AMOLED 丢帧变黑，无背光可关）。

**AIDOL BSP**（JD9855 360×360 圆形 MIPI-DSI 屏 + CST816S 触摸）：
- 单 lane DSI 300Mbps、DPI 15MHz、RGB565；LVGL 直接画进 PSRAM 双帧缓冲，DPI 扫描另一块（DOUBLE_DIRECT，无拷贝无撕裂，**不占内部 DMA 弹跳缓冲**——P4 路线与 216 根本不同）。
- 背光 LEDC PWM（GPIO26，10bit/5kHz）；`set_brightness` = 背光占空比；**出厂默认亮度 50%**（低于 216 的 70%——LCD 背光观感刺眼，用户调过后以用户值为准）。**无 `panel_sleep` 钩子、有 `display_pause`**：灭屏进真实浅睡——P4 DSI PHY 无浅睡保持，暂停拆整条显示链、恢复重建重画（背光 0）；无 panel_sleep → 状态机闪帧执行器不注册，产品构建又因隐私禁用闪帧 → 灭屏反馈能力与 216 不同（见 §12）。
- `round=true`；`oled` 未置位（LCD 背光漏光，黑不是真黑）；SAFE 暗屏 = 背光脚拉低。
- 观感偏白/刺眼的根因是 LCD 背光漏光 + 冷白点（非寄存器配置丢失）；缓解 = 降默认亮度 + 护眼暖色覆盖。

**开放项**：FSM 降亮/位移参数待标定；216 `corner_px` 待标定；AIDOL 灭屏浅睡未做；护眼暖色强度上限（约 18%）观感待机主目视确认。
细节：[design/interaction-modes.md](design/interaction-modes.md)、[design/feedback-contract.md](design/feedback-contract.md)。

## 5. 音频 / AEC

**共享设计**：`muse_audio.c` 统一开闭/音量/麦增益/重采样，开 codec 前按 `muse_audio_dma.c` 预算守卫内部 DMA（不够就拒绝并稍后重试，绝不带病启用 I2S）；`muse_voice.c` 语音循环按 `echo_cancelled()` 自动半双工/全双工。**两板音频前端拓扑等价**：ES8311 放音 + ES7210 采音，MIC3 是扬声器硬件回声参考（216 的 MIC4 悬空）。

**共享前端 `boards/s3_216_afe.c`（两板共用）**：
- 一个 I2S 口全双工：TX 标准立体声 → ES8311；RX TDM 4 槽 ← ES7210（槽0=MIC1 主麦、槽1=MIC3 回声参考，槽序待台架终确认）。路由参考公开 MIT 开源实现（78/xiaozhi-esp32 BoxAudioCodec，归属见 `esp32/devices/licenses/xiaozhi-esp32.txt`）。
- **esp_aec 直连**（`aec_create_from_config`，FD_LOW_COST），MIC3 与 MIC1 同步 → 无需播放延迟队列；**弃完整 esp-sr AFE**（esp-dl 链接膨胀 +1.78MB，216 的 4M 槽装不下；release 门测试 `tests/test_mic3_release.py` 断言无 esp-dl/wakenet）。
- DMA 6×128（约 10KiB 内部），AEC 缓冲在 PSRAM；ES7210 每次 open 归零增益 → 每次重设（主麦 30dB / 参考 27dB 为**占位值，待标定**）。
- 前端失败 → 各板退路：216 回 BSP 双麦半双工；AIDOL 回自建标准立体声双麦（`mic_slot=0`）。

**216 BSP 特有**：配网期 `audio_init` 故意返回 NO_MEM（I2S+AEC 约占 28KiB 内部 DMA，配网动画需要），配对后首次读写再开；BSP 退路也有 `bsp_dma_fits` 守卫。
**AIDOL BSP 特有**：引脚经 `aidol_audio.h` 重映射（MCLK13/BCLK12/WS10/DOUT9/DIN11/PA21），codec 挂 HP I2C1；无配网期延迟（P4 内部 RAM 宽裕）。

**标定现状**：216 localtest 台架已跑通（L2 软件 AEC lag 21.8ms/peak 0.955；L1 硬件参考 lag 1.8ms/−47.4dBFS；ERLE 11.8dB **待标定**）；AIDOL 上机 `MIC3 AEC ready`（512 样本块）+ 麦自检 −29.8dBFS，**两板增益都未定标**。
**开放项**：两板增益/ERLE 台架定标；216 TDM 槽序与 MIC4 悬空终确认；真实通话全双工插话需配网后验收。
细节：[design/aec.md](design/aec.md)、[SPEC.md](SPEC.md) §4.3/§11.3。

## 6. 存储 / 文件系统

**共享设计**：NVS 存设置/配对/时钟偏好；LittleFS `files` 分区挂 `/files`（账号头像缓存 `/files/.muse-avatar-v1/`、文件模式头像包、应用图片）；`main/avatar_files.c` 是共享挂载 owner——**挂载失败绝不格式化有数据的分区**，只有整块全空白才自动格式化；换主人时 `owner_data.c` 擦 apps/files/mg_queue。OTA 不重写分区表（旧表升级来的板没有新分区）。

**216**：16MB flash，`partitions_muse.csv`：双 4M OTA 槽 + nvs 48K + apps 2M + **files 4M @0xA30000** + mg_queue 1856K。**files 分区已初始化**（4MiB LittleFS 镜像含土豆包，写入+校验通过，重启无挂载错误）→ `CONFIG_MUSE_AVATAR_FILE_MOTION=y`（头像包出 flash 应用槽，省约 254KB）。TF 卡 1-bit SDMMC，未挂载使用。
**AIDOL**：32MB flash，`partitions_aidol_p4.csv`：双 **8M** OTA 槽 + files 4M @0x1230000。**files 未初始化** → 头像包保持内嵌（`FILE_MOTION` 未开）。TF 4-bit 硬件在，未挂载使用。

**开放项**：AIDOL files 初始化（之后可同样省应用槽）；TF 两板都未用（头像冷库是远期方向）。
细节：[design/avatar.md](design/avatar.md)、[design/memory-budget.md](design/memory-budget.md)。

## 7. 内存预算

**共享设计：四道构建门（flash/DIRAM/SRAM/PSRAM，三个脚本）+ 运行期探针**（216 DMA 崩溃复盘的直接产物——静态门拦不住运行期分配，必须两层）：
1. `tools/check_flash_size.py`：镜像对板级 OTA 槽（216 4MiB / AIDOL 8MiB），**90% 告警 / 98% 失败 / 超槽拒刷**。
2. `tools/check_memory_budget.py`：esp_idf_size 读 map，内部 DIRAM **>60% 告警 / >75% 失败**（S3-only）。
3. `tools/check_ram_budget.py`：自解析 map，内部 SRAM 同阈值 + **PSRAM 静态（含 XIP-from-PSRAM 拷贝，按 64KB MMU 页取整）>70% 告警 / >85% 失败**；`--boot-log` 解析启动 DMA 探针行，最大连续块 <16KiB（TLS 发送预留）告警——仅提示，不拦构建。
三个脚本都挂在 `board.sh` 构建后。运行期：`muse_audio_dma_probe` 里程碑探针 + `dma_fits` 分配守卫（不够就拒绝，不崩溃）。

**构建工具（门禁之外）**：刷前 token 镜像校验（`sdk_token_guard.py image`，fail-closed 拦刷）+ token 指纹打印（fail-open）+ 本地尺寸趋势（`size_trend.py`，fail-open 抓阈下蠕变，绝不挂构建）。见 [DEV_WORKFLOW.md](DEV_WORKFLOW.md) §5。

**构建效率**（细节：[DEV_WORKFLOW.md](DEV_WORKFLOW.md)）：ninja + ccache（累计命中约 90%）；`MUSE_INCREMENTAL=1` 同板连续增量改 1 文件约 **27s**（默认路径约 110–136s）；迭代只编 release 单板，验收才双板 + localtest；A 档零风险裁剪已落（LVGL examples/demos + 未用内置组件排除，每板少编约 **361 个编译单元**，固件 flash 字节不变）。

**216（S3：512K SRAM / 8MB octal PSRAM）**——紧板，杠杆已用尽次序：栈入 PSRAM（约 34.8K）→ helper 任务栈入 PSRAM（上游 #384）→ **lazy-BLE 白名单 + 配网后释放 BLE**（上游 #364，合计再腾约 49K）。实测参考（file-motion 基线时点）：**≈3,543,040 B = 4M 槽 84.47%，DIRAM 48.98%**（最新值以门禁输出为准）。
**AIDOL（P4：768K HP SRAM / 32MB PSRAM）**——裕板：同开栈入 PSRAM 两开关；hosted SDIO 内存池入 PSRAM + DMA 预留推迟到 app_main（早期构造器内存不足的修法）；**CPU 360MHz**（rev v1.3 上 400MHz 时钟初始化失败——「P4 400MHz」是芯片标称，非本板运行值）。实测参考：**≈4,001,792 B = 8M 槽 47.71%，DIRAM 28.53%**；启动后剩余内部约 316K、PSRAM 约 26.8M。

**开放项**：TLS 16K DMA 预留配网后实测（栈入 PSRAM 后约 16K 压线，BLE 释放后约 47–57K 宽裕，推算未上机）；运行期碎片无静态门可拦，靠探针+实测。
细节：[design/memory-budget.md](design/memory-budget.md)。

## 8. 互联（Wi-Fi / BLE / C6）

**共享设计**：Wi-Fi 是主路（云会话/TTS/NTP 都走它）；BLE 是配网工具（Muse Link App 经 GATT 写 Wi-Fi 凭证 + token）；SAFE 模式保留 BLE 配网 + `device.unpair/set_vm/reset_vm/list_vms` 控制台命令 → **换绑/重配网不需要刷机**。

**216（S3 原生射频）**：**BLE 仅配网（路线 A，已定案）**。lazy-BLE：已配网启动不再早起 BLE 控制器（省约 41K 内部 DMA；另有 16.6K IRAM 需编译期裁剪才能省）；重配网走 Settings「Re-provision」行（二次确认）→ 重启进 setup。**铁律：`esp_bt_mem_release` 后绝不原地 re-init BLE**（30K 连续块已碎片化），一律重启。NimBLE host 内存在 PSRAM；Wi-Fi 静态 TX 缓冲保持 8（性能优先）。
**AIDOL（P4 无射频）**：Wi-Fi/BT 全在 **ESP32-C6，经 ESP-Hosted SDIO slot1 4-bit**（复位 GPIO54）；P4 本地 BT 控制器禁用，NimBLE 经 hosted VHCI。host 2.12.13 ↔ slave 2.12.8 握手已验证（24 AP 扫描 + BLE 广播）；**hosted 路径不做 `mem_release`**（控制器内存在 C6，216 的释放杠杆不适用）。

**SoftAP 配网兜底：加固完成，编译宏保持关（决定）**。#886 六项评审问题核实已正确 + 补齐三项宿主回归（test-only）；`CONFIG_MUSE_WIFI_PORTAL` 默认 n 且门控 S3_18 板，两产品板未编译 → 当前 RAM 成本 0。启用延后到 BLE 配网实机确认可靠（SPEC §8.7 D1）。

**开放项**：手机配网 + Muse SDK token（机主操作）解锁真云端验收；C6 slave 升 2.12.13 可选（握手已成功，非必须）；SAFE 手动进入 + 换绑实机时序未验；216 手机重配对端到端待验。
细节：[design/connectivity.md](design/connectivity.md)。

## 9. AI / 语音

**共享设计**：`muse_voice.c` PTT（按住 250ms 起说话，点按不算）+ 回合状态机（IDLE/LISTENING/THINKING/SPEAKING）；`muse_chat_session.cpp` 云会话（回复文字增量到达）；`muse_voice_call.cpp` Mode A 实时通话（`/voice/realtime`，会话任务↔语音任务经命令/事件队列 + 流缓冲，代号围栏防迟到事件串台，barge-in 冲刷有握手）；打断三级：L0 按键（保底）/ L1 硬件回采 AEC 语音插话（两板前端已接）/ L2 软件 AEC（216 退路，未定标）。唤醒词 opt-in 默认关（release 不链接 wakenet）；点按打断上游 #900 已合并但一期编译排除。**管线加固已实现**：扬声器关纯文字（不发 TTS 请求）、speaking cap 豁免 + stall watchdog、全文保留 + 溢出报告、edge ring 背压 + 进度 watchdog。

**216**：S3 240MHz 双核，AEC 前端约 89% 单核（完整 AFE 口径；esp_aec 直连 FD_LOW_COST 更轻）；内部 RAM 紧 → 配网期延迟开音频、AEC 缓冲 PSRAM。
**AIDOL**：P4 360MHz 双核 RISC-V，AEC 算力余量大（约 47% 单核口径）；麦自检已过，27dB 增益起点待复测。

**开放项**：真实云端通话/404 回退/全双工插话/通话中 AEC+动画共存，全部等配网+token；连续对话（FR-17）与回复后收听窗（FR-18）二期。
细节：[SPEC.md](SPEC.md) §4/§5、[design/aec.md](design/aec.md)。

## 10. TTS

**完全共享，无板级分支**（两板 overlay 同开 `CONFIG_MUSE_TTS_EDGE=y` + `CONFIG_MUSE_REALTIME_VOICE=y`）：
- `muse_tts_policy.c`：**Mode A**（Muse 原生实时通话）/ **Mode B**（外部 TTS，默认 Edge）双模式；AUTO 默认——首次点按通话即试探，账号 404 → 缓存 REJECTED 无缝回落 B（后续直走 B，零额外每呼延迟）；成功 → ALLOWED；超时/5xx 不算能力裁决。FR-13 手动覆盖：Auto / 强制 B（永不试探）/ 强制 A（仅 ALLOWED 可点）。
- **服务商注册表**（最多 4 个，Edge 内置默认）+ **按服务商音色目录**：注册时一并交编译期目录（`muse_tts_voice_t`：id+友好名+语言区域）；设置页列**当前服务商**的目录、音色行显示友好名不显原始 id；切换服务商时目录外的已存音色自动重置为默认（""）。**第三方首次使用告知门**：未确认前任何回复文字不外发；告知按服务商名记、文案用服务商显示名；换服务商重新武装告知；备用服务商继承主授权。偏好持久化 NVS `muse_tts`。
- **键控鉴权 + 自动切备用（已实现）**：`muse_tts_key.c` 管 NVS 凭据（命名空间 `muse_tts_key`；配网下发 `tts.key`/`tts.region` 或设置输入/清除）；连续 3 次合成失败（`MUSE_TTS_FALLBACK_FAILS`）自动切**已持久化的备用服务商**，继承主授权，成功清零计数，手动选择清除自动切换；设置页有 key/备用行（含中文）。**Azure AI Speech 为编译门控第二服务商**（`CONFIG_MUSE_TTS_AZURE`，默认关，depends VOICE_SESSION && SPIRAM）。TTFB 超预算触发尚未实现（当前为失败计数触发）。
- **策略与 Edge 解耦**：编译门 `CONFIG_MUSE_TTS_POLICY`（由 Edge 等 provider `select`），政策/设置/glue 不挂在 `CONFIG_MUSE_TTS_EDGE` 下——Edge 只是注册服务商之一，接第二家不需要动政策层。
- Mode B 管线：Edge 24kHz MP3 流 → minimp3 → 16kHz → 扬声器；流式减首字延迟；Silent/回复音量 0 → 转文字（不发 TTS 请求）。
- 能力缓存接线已完成（`call_outcome` 经 `muse_voice_call_set_gate` 接真实 0/404）。

**开放项**：真实账号 404/成功路径上机；真实 key/自动切备用上机（T-25）；第三家服务商按需接入（注册表/目录/告知缝已留好）。
细节：[design/tts.md](design/tts.md)。

## 11. 头像 / UI

**共享设计**：
- **头像**：默认毛绒土豆（MAVPK01 包，192px/12fps/5 片段约 203KB），`muse_avatar_motion.c` 用 **tinyh264 软解**（两板同一管线）。PSRAM 预算守卫（512K 预留 + 解码器按 SPS 实算）、内部 SRAM 门槛（216 40K / 其他 48K）、通话/收听态限速播放保音频 CPU；账号头像**默认关、opt-in**，开了才同步替换；个人静帧无片段，收听提示用麦克环+电平表（不动账号图）。收听态土豆复用 IDLE 片段（眨眼/轻摆）。
- **通话 UI 回退 SDK 默认共存**：头像全程可见；LISTENING=全幅头像+麦克环+电平表；SPEAKING=缩头像+底部 3 行滚动尾字幕（防遮挡守卫 `top ≥ art_bottom+6`）。**几何按板自适应：480 → 头像 256px + 3×20px 字幕；360 圆屏 → 160px + 3×16px，保圆屏安全区**。Mode B 整页阅读保留。
- **UI 体系**：16/20/28 字号体系 + 运行时中英切换；中文 Noto CJK 16px 子集（3500 一级字 + UI 并集）；控制栏顶部下拉（24px 边带/40px 行程）+ 播放中边缘滑调音量 + 边界 earcon；**设置 5 组**（声音与语音/显示/网络/隐私/系统；单一毁灭入口=系统组恢复出厂）+ 层级列表（最深 3 层）+ 圆屏/圆角安全区 + 首次下拉提示；版本行紧凑 + 右滑返回；导航 Close/Back 缩小 + 上滑退出设置。显示组**护眼暖色滑条**（§4）；系统组**「电池与充电」子页**（仅 216，§3）；声音与语音组音色行显示**当前服务商目录的友好名** + **TTS key/备用服务商行**（§10）。
- **状态栏常驻元素**：电量**图标 + NN% 数字**；充电闪电/充满满格/≤15% 红；**读数未知 = 中性灰空电池轮廓**（警告三角留给真正告警）；Wi-Fi 三态——已连接=强调色、连接中/失败=琥珀、**离线或未配网=灰 + 对角斜杠**（`muse_wifi_icon.h` 纯函数，`lv_line` 叠加不改字体）；时间未校时「--:--」；静音时显示静音图标，未静音且有声音播放时显示扬声器。麦克风监听图标仅唤醒词开启时出现；BLE 图标在产品栏隐藏。**布局按屏形**：216 方屏 480 顶行 y=12 宽松；AIDOL 圆屏 360 顶弦 y=20 可用约 165px，间距 4px、紧凑字号防溢出。
- **按键角色**（`muse_key_roles.c`，SPEC §5.4）：三抽象角色 MAIN（说话）/AUX（辅助）/POWER（退出说话，永不算说话）。216：KEY3=MAIN、BOOT=AUX（长按 1.5s 设置/双击配网/灭屏短按唤醒）、PWR=POWER（PMU 锁存）。**AIDOL 单键复用**：BOOT47=MAIN，未配网时长按 1.5s 进配网；设置主路 = 触摸下拉（两板一致）；无 POWER 角色键。
- **反馈契约**（`muse_feedback.c`）：两档 earcon + Silent/DND + 能力兜底梯；216 灭屏闪帧执行器（AMOLED 自保持帧 + 低亮 SLPOUT）；**AIDOL 无 `panel_sleep` 钩子 → 闪帧执行器不注册**，兜底梯落到音频/文字（马达已接线，振动档可用）。关机反馈中文。
- **时钟**（`muse_clock.c`）：NTP（Wi-Fi 起来后）+ 手机对时 + 板级 RTC 断电保时；默认 24 小时制 + UTC+8。**216 有 PCF85063 RTC（`rtc_read/write` 已接）；AIDOL 无 RTC 钩子** → 断电丢时间，回到「--:--」直到对时。

**开放项**：账号 HD 头像派生/口型同步非一期；中文目视确认待机主；AIDOL CW2015 复验通过前状态栏只能显中性轮廓（§3）。
细节：[design/avatar.md](design/avatar.md)、[design/ui.md](design/ui.md)、[design/feedback-contract.md](design/feedback-contract.md)、[design/interaction-model.md](design/interaction-model.md)。

---

## 12. 产品侧能力差异矩阵（硬件差异如何进入产品体验）

**总原则：产品逻辑与意图两板共享；体验按板自适应；部分功能按能力门控。两板不是像素级一致，也不应是。** 共享的是「按住说话、点按打断、下拉控制栏、设置组语义、反馈契约、TTS 双模式」这些**意图与契约**；落到屏上/键上/灯上时按下面六类差异分化。

分类口径：**自适应** = 同一功能，布局/参数随硬件变；**能力差异** = 硬件有无决定功能存在与否（能力门控）；**体验差异** = 功能都在，但感受/语义不同；**调校差异** = 功能相同，逐板标定参数不同。

| # | 硬件差异 | 216 | AIDOL | 产品体验后果 | 分类 |
|---|---|---|---|---|---|
| 1 | **屏幕形状/分辨率**：480×480 圆角方屏 vs 360×360 圆屏 | 弦宽约束小：头像 256px、字幕 3×20px、设置组名 28px、`corner_px=40` 内缩；状态栏顶行 y=12 可用宽约 440px | 圆屏弦宽安全区：头像 160px、字幕 3×16px、组名 20px、英文详情行按弦宽换行/省略、滚动指示改圆弧；状态栏顶弦 y=20 可用仅约 165px，间距收 4px、百分比紧凑字号 | 同一套布局/同一组设置项，**可见密度与排版不同**；圆屏长文案更早换行/截断，滚动可达性靠安全区内缩保证 | **自适应** |
| 2 | **按键**：216 三键（BOOT0/PWR→PMU/KEY3=GPIO18）vs AIDOL 仅 BOOT47 可读（电源键走 EC190707 硬件长按，不进 GPIO） | KEY3 说话、BOOT 辅助（长按设置/双击配网/灭屏唤醒）、PWR 退出说话；**KEY3 兼 SAFE 键** | **单键复用**：BOOT47 说话/打断，未配网长按 1.5s 进配网；设置主路靠触摸下拉；**无「退出说话」专用键**；SAFE 键=BOOT47 | 核心手势契约一致，但**强制配网入口、设置兜底路、SAFE 手势、退出说话方式都不同**；AIDOL 无法做双键组合 | **能力差异**（键数）+ **自适应**（手势映射） |
| 3 | **电池/充电**：216 AXP2101（USB/充电状态/终止信号/充电使能全有）vs AIDOL CW2015 电量计（**VBUS 不到 P4**）+ TP4057 独立充电芯片（无控制线） | 充电闪电/百分比、「充电时保持亮屏」设置（DONE 判定）、charge-dark、3300mV 关机/3600mV USB 恢复、PWR 软关机；**充电保护（FR-07）**：80/85/90/100% 上限、默认 90% 开（带电池台架延后） | **无充电指示、无插电检测**、「充电时保持亮屏」设置隐藏；**充电保护不可行**（TP4057 自主充满），设置整行隐藏；低电=开机预检 ≤3300mV 深睡 120s 复测（≥3600mV 才起，RTC 看门狗监督）；软关机=深睡；**CW2015 gauge_init 已落，上机复验待做**（复验前状态栏中性空轮廓显未知） | 「插电了吗/充满了吗」在 AIDOL 上**不存在**；「充到 90% 停」只有 216 有；低电恢复路径语义不同（216 插电即醒 vs AIDOL 定时复测） | **能力差异** |
| 4 | **显示技术**：AMOLED 自发光（黑=像素关）vs LCD 背光（黑=漏光） | 真黑 + 深色主题默认；防烧屏生效；灭屏 SLPIN 自保持帧 → **灭屏闪帧反馈可用**；灭屏 LVGL 停 + CPU 浅睡省电；出厂默认亮度 70% | 背光漏光 + 冷白点 → 观感刺眼/头像偏白（根因已定）；**防烧屏策略不生效**（`oled=false`）；无 `panel_sleep` → **闪帧反馈不可用**（兜底梯落音频/文字/振动）；灭屏背光 0 + `display_pause` 拆显示链进浅睡（DSI PHY 无浅睡保持，恢复重建）；**出厂默认亮度 50% + 护眼暖色滑条** | 「灭屏一眼知道状态」的闪帧通道只有 216 有；常亮/灭屏的功耗与护眼语义不同；护眼两项两板通用但 AIDOL 更需要 | **体验差异** + **能力差异**（闪帧/浅睡门控） |
| 5 | **振动**：AIDOL 有马达（GPIO46，已接线）vs 216 无 | 无 `buzz` 钩子 → 触觉通道不存在，反馈走闪帧/earcon/文字 | **`buzz` 已接线**（开/关两态，无力度控制）；说话阈值/配网确认可振动 | 反馈契约的「触觉」档在 216 永久缺失、在 AIDOL 可用——契约同一份，执行器按板注册 | **能力差异**（216 硬件无） |
| 6 | **音频标定**：两板 ES7210+MIC3 回采拓扑等价 | 需从头台架标定（主麦/参考增益、ERLE；localtest 已跑通方法，release 增益仍是占位 30/27dB 待标定） | 27dB 参考增益起点 + 主麦 idle 30/对话 9dB 切换、槽序已接进源码，仍需本板复核 | 插话能力两板同一契约，但**可用时间点和调校工作量不同**；标定未完成前不得宣称「已定标」 | **调校差异** |

**给产品决策的三句话**：
1. 改产品逻辑（手势契约、设置语义、反馈契约、TTS 策略）→ 改共享核，两板同时生效。
2. 改硬件相关表现（布局、键映射、电源语义、亮度/色温）→ 改板文件或能力位，共享核只读 `muse_board_t`。
3. 承诺功能前先查能力位：`buzz`/`panel_sleep`/`charged`/`charge_enable`/`rtc_read`/可读键数——**NULL 钩子就是产品上「这个板没有这件事」**，不要用文案假装它有。

---

## 13. 开放项汇总

| 项 | 状态 |
|---|---|
| 设置 IA 5 组 + 护眼暖色 + AIDOL 亮度 50% + 状态栏元素 + 充电保护 + TTS 音色目录/解耦 | **已合入** |
| TTS 键控 NVS 鉴权 + 3 次失败自动切备用 + Azure 编译门控（默认关）+ key/备用设置行 | **已合入**（宿主测试绿；真实 key 上机待验，T-25） |
| TTS 管线加固（扬声器关纯文字/背压/看门狗/全文保留）+ 降级模式 LVGL 锁 + AIDOL RTC 看门狗 + 关机反馈中文 | **已合入** |
| AIDOL 马达 buzz（GPIO46） | **已接线**（开/关两态） |
| CW2015 gauge_init（唤醒+profile+quick-start） | **已实现**（宿主测试覆盖；上机复验待做） |
| SoftAP 加固（#886 回归覆盖，test-only） | **已合入**；编译宏保持关，启用延后到 BLE 验证 |
| token 镜像校验 + 尺寸趋势 + 提交历史线性化 | **已落地** |
| 216 充电保护带电池安全台架（到档停/无过充/24h 防乒乓/OCV 核对） | **延后**：216 当前无电池；宿主测试 + 无电池失效安全已确认，台架未做不宣称通过 |
| AIDOL CW2015 上机复验 | 待上机（init 修复已落；复验前状态栏中性空轮廓显未知） |
| AIDOL files 分区初始化 + FILE_MOTION | 未做（216 配方已验证可复用） |
| 两板 AEC 增益/ERLE 定标 | 待标定（方法已跑通，占位值 30/27dB） |
| 真云端验收（配网+token 后）：Mode A 404 回退、全双工插话、通话+AEC+动画共存、SAFE 换绑、TLS 16K DMA 实测、TTS 真实 key/自动切备用 | 待机主手机配网 + Muse SDK token |
| 216 低电关机/充电恢复实机、AIDOL 低电实机 | 已实现+宿主测试，未上机 |
| C6 slave 升 2.12.13（主从版本一致） | 可选（2.12.8 握手已成功） |
| 216 `corner_px=40`、FSM 降亮/位移参数、双击/长按窗口 | 待标定（SPEC 提案值） |
| TTFB 超预算自动切备用 | 未做（当前触发器为失败计数） |
| 216 QMI8658 IMU、两板 TF | 未用（非一期） |
| 旧设置 UI 退役、AEC 模块去 216 命名 | 后续整理项（不阻塞） |

## 14. 核对口径

- 代码：`muse-product`（上游 base `dfff3ea5`；本页 file 引用相对 `esp32/`）。
- 尺寸/DIRAM 数字为 file-motion 基线时点实测参考；后续特性合入后的精确值以 board.sh 门禁输出为准。
- **面板型号口径**：216 = **CO5300**（板文件注释 + 官方原理图 + BSP 驱动一致）。
- **AIDOL CPU 口径**：**360MHz**（rev v1.3 上 400MHz 失败；「P4 400MHz」为芯片标称，非本板运行值）。
- 实测 vs 推算：AEC lag/ERLE、麦自检、启动内存余量为设备实测；TLS 16K 压线、AFE 单核占比为推算/历史口径，未在当前 release 上复测。
- 诚实口径：宿主测试绿 ≠ 上机验证；未上机项一律标「待上机」。