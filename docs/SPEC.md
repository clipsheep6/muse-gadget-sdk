# SPEC — Muse 个人语音终端实现规格

**DRAFT v1.0.1（待机主定稿）** · 需求权威来源：[PRD.md](PRD.md)（18 条 FR）· 架构总览：[DESIGN.md](DESIGN.md)。

> **EN summary (overview).** Implementation spec translating the PRD into
> technical design: one `esp32/` project builds two boards (Waveshare
> ESP32-S3-Touch-AMOLED-2.16 = `s3-216`; PDTECH AIDOL badge ESP32-P4+C6 =
> `aidol-p4`). Shared product core in `components/muse/` (key roles, feedback
> engine, display FSM, TTS policy with keyed NVS auth + 3-failure auto-fallback
> + compile-gated Azure, status bar, settings, resend, recovery); board
> differences behind `muse_board_t` hooks. Hardware-reference AEC (ES7210 MIC3
> + standalone esp_aec) enables full-duplex barge-in. Four build memory gates
> (flash/DIRAM/SRAM/PSRAM) plus runtime DMA probe; token image check before
> flash; fail-open size trend. Sections: architecture (§2–3), audio (§4),
> state machine (§5), UI (§6), status display (§7), cloud contracts (§8),
> memory/flash (§9), tasks (§10), acceptance (§11), open items (§12).
> Draft pending the owner's finalization; on-device-unverified items are
> marked 待上机.

本文把 PRD 的产品需求翻译成可实施的技术设计。产品决策（做什么、分期、验收口径）以 PRD 为准，本文只写怎么做。
代码引用路径相对 SDK 仓库根（带 `esp32/` 前缀），短路径相对 `esp32/components/muse/`。上游基线 `dfff3ea5`（`meta/muse-gadget-sdk`）；产品分支 `muse-product` 在其上以线性提交序列开发（工作流见 [FORK_WORKFLOW.md](FORK_WORKFLOW.md)）。

## 1. 概述与范围

### 1.1 实现目标
实现 [PRD.md](PRD.md) 的全部 18 条功能需求，按 PRD §9 分两期：
- **第一期（P1，T1–T19）**：亮屏按住说话端到端（模式 B 可打断回合 + 按键打断保底 + 产品核心 + 控制/设置/状态显示 + 内存开关与门禁）+ **语音插话**（MIC3 硬件回声参考 + 独立 `esp_aec` 全双工，逐板标定）+ **模式 A 实时通话（账号门控可选）** + 低电保护 + **充电保护（仅 216，FR-07；带电池台架延后）** + 默认土豆头像与账号头像 opt-in。第一期保留灭屏 seam（反馈契约/按键状态/显示 FSM 含灭屏语义），第二期不返工。
- **第二期（P2）**：灭屏旅程（独立分期）+ 连续对话（FR-17）+ 回复后收听窗（FR-18）+ 通知（FR-08）+ 待机时钟 + 抬腕唤醒（仅 216）+ Wi-Fi 打盹可靠性 + 低电语音播报增强。

分期范围以 PRD §9 为唯一权威，本文不重复划分，只在任务清单（§10）标注每项属哪一期。

### 1.2 基座与 fork/sync 策略
- 基座：上游 Muse Gadget SDK，产品分支 `muse-product`，上游 base `dfff3ea5`。
- 本产品依赖的上游能力均已合并并被复用：TTS provider 钩子（PR 828）、`sound.play` MP3 播放（PR 751）、全双工/插话钩子（PR 792，`echo_cancelled`/`barge_in`/duplex gate）。
- 长期策略：长期 fork 一个版本 + 定期同步上游（[FORK_WORKFLOW.md](FORK_WORKFLOW.md)）。自维护部分 = 每板板文件、板侧 AEC 与标定、产品 UX 共享核。upstream-adopt 提交单独成笔（标注「adopt upstream #N，上游合并后丢弃」），便于 sync 时机械丢弃。
- 同步时盯上游动向：Gadget API 系列 PR、证书 pinning、issue 508（实时通话下行全零 PCM，模式 A 联网验收前必须验证）。
- 连续对话没有现成上游实现（PR 269 已关闭未合并），FR-17 自行设计（§4.5），公开开源项目仅作设计参考。

### 1.3 范围外
PRD §4「不做/已移除/延后」清单全部不在本 SPEC 范围：摄像头、投屏、高清动画头像、WASM 小应用、多指手势、硬件音量键、自动亮度、自定义头像包/视频头像、儿童/老人专项适配；**本地回复重播、离线留言跨重启持久化与保留时限、VI/PT 语言、土豆 dance/celebrate 动效已移除**。唤醒词检测复用上游能力，默认关闭。

## 2. 架构

### 2.1 共享核 vs 板级
沿用 SDK 既有分层，不新造抽象层（PRD §7）。`muse_board.h` 明示：板文件之上的 UI、语音循环、设置、Muse 聊天全部共享；每块板在 `boards/` 填一个 `muse_board_t` 结构体，由 `muse_board_get()` 返回，Kconfig `choice MUSE_BOARD` 选板（`MUSE_BOARD_WAVESHARE_S3_216` / `MUSE_BOARD_AIDOL_P4`）。`tools/muse/board.sh build s3-216|aidol-p4` 分别出两个目标（esp32s3 / esp32p4）。**共享核心逐字节一致**；AIDOL 仅新增板级支持文件，全部由 Kconfig 门控。

| 层 | 内容 | 落点 |
|---|---|---|
| 共享产品核（两板一致，做一次） | 交互状态机与三级深度、反馈契约引擎、TTS 双模式选择、打断语义、控制栏/设置/状态显示、离线 RAM 补发、错误恢复、头像 | `components/muse/` 内产品模块（§2.2） |
| 板级（封在板文件 + Kconfig + 能力门） | SoC/Wi-Fi/显示/触摸/电源/按键/马达/AEC 前端 | `muse_board_t` 钩子 + 板文件 + `devices/sdkconfig.*` overlay |
| 上游复用（不改） | 回合状态机骨架、语音循环、聊天会话、配网、OTA 框架、minimp3 解码 | 现有上游代码，产品核在其上挂钩 |

能力门控原则：钩子为 NULL = 该板无此能力，共享核自动降级，不报错。例：`buzz` 为 NULL 即无马达，振动反馈跳过走兜底梯。

### 2.2 模块分解
产品模块全部放 `components/muse/`（板级驱动放 `boards/`），遵循 SDK 单组件惯例，按功能 Kconfig 门控追加（CMakeLists）。**核心编辑是最后手段且单独成 commit**；新模块走「seam（≤~32 行核心接缝）→ 模块新文件 → 注册接线」三段式。

| 模块 | 职责 | 对接 |
|---|---|---|
| `muse_tts_edge.c` / `muse_tts_drm.c` | Edge TTS provider：WSS + DRM v2 时钟令牌 + 流式 MP3（24kHz 单声道） | 上游 `muse_tts.h` provider 缝 |
| `muse_tts_azure.c` | Azure AI Speech 流式 provider（键控，Mode B 第二服务商）；编译门 `MUSE_TTS_AZURE` **默认关**（depends VOICE_SESSION && SPIRAM，select MUSE_TTS_POLICY） | 策略注册表 |
| `muse_tts_key.c` | 键控服务商 NVS 凭据（命名空间 `muse_tts_key`）：配网下发 `tts.key`/`tts.region` 或设置输入；解析不改值缓冲；无日志泄漏 | 策略层、配网命令、设置页 |
| `muse_tts_policy.c` | 语音模式选择（AUTO/B/A）、账号能力试探与缓存（404=未开通）、服务商注册表（≤4，Edge 内置默认）+ 按服务商音色目录、首次告知门（按服务商名）、备用跟随主授权、**连续 3 次合成失败自动切持久化备用**（`MUSE_TTS_FALLBACK_FAILS`，手动选择清除自动切换）；编译门 `MUSE_TTS_POLICY`（与 Edge 解耦） | `muse_voice_call_ready()`、`muse_tts_set_provider()`、NVS `muse_tts` |
| `muse_key_roles.c` | 按键边沿分类成语义手势（按住说话/单击/双击/辅助键），双击判定窗，按状态派发 | `muse_input.c` 边沿入口、`muse_board_t.poll_buttons` |
| `muse_press_gate.c` | 起始提示音门：开麦前播完上升短音；五时点记录 | `muse_voice.h` talk-press 缝、`muse_feedback_start_preroll` |
| `muse_feedback.c` | 反馈契约引擎：earcon 表、Silent/DND 两档、能力兜底梯（振动→闪帧→文字）、未读标记；关机反馈中文 | `muse_audio_chirp()`、`muse_board_t.buzz` |
| `muse_display_fsm.c` | 显示电源三态 × 交互态 × 深度三级；默认亮度 216 70%（AIDOL 板级覆写 50%）；AMOLED 防烧屏（像素位移/闲置降亮/超时灭屏）；quiet-turn；降级模式 LVGL 跨任务锁 | `muse_state_set_asleep`、板 `panel_sleep/display_pause/set_brightness` |
| `muse_control_ui.c` / `muse_status_bar.c` / `muse_wifi_icon.h` | 常驻状态栏（电量图标+NN%、时钟、Wi-Fi 三态映射纯函数；未知电量中性空轮廓）、下滑控制栏、回复播放中边缘上下滑调音量、边界反馈 | LVGL、`muse_ui.c` 顶层、`muse_settings.c` |
| `muse_settings_product.c` | FR-13 五分组设置页面与逻辑；护眼暖色滑条；系统组「电池与充电」子页（`charge_enable` 能力门控）；音色目录列表（友好名）；TTS key/备用服务商行 | `muse_settings_ui.c`、`muse_settings.c` NVS、`muse_lang.c` |
| `muse_clock.c` | NTP 校时 + RTC 保持（216）/软件计时（AIDOL）+ 时区/12-24 制（默认 24h+UTC+8）+ 无效态 | `esp_sntp`、`boards/pcf85063.c` |
| `muse_resend.c` | 离线留言 RAM 补发规则（无幂等键，完整上传未确认不盲重发） | `muse_voice.c` PSRAM 待发队列、`muse_chat_session.cpp` |
| `muse_recovery.c` | 错误分类 → 可理解提示 + 恢复办法（FR-09/10/11），含面板故障态 | `muse_state_set_mode(ERROR)`、OTA/配网失败回调 |
| `muse_battery_policy.c` | 低电两档（15%/10%）+ 危急关机（`shutdown_mv` + 连续读数）+ 充电重新武装；纯逻辑宿主可测 | `muse_battery.c`、板 `read_power`/`power_off` |
| `muse_charge_limit.c` | 充电上限状态机（FR-07，纯 C 宿主可测）：回差 5%/连续 3 次确认/120s 最小停留/未知 5 次失效安全/充满兜底/中途调档立即生效 | 输入任务电源读数路径、`muse_board_t.charge_enable`、NVS `chg_prot`/`chg_limit` |
| `muse_avatar_motion.c` / `muse_avatar_pack.c` / `muse_avatar_render.c` | 默认土豆内置动效（MAVPK01/tinyh264/192px/12fps，5 状态）；账号头像 opt-in 互斥；file-motion（216） | `main/avatar_sync.c`、`/files` 分区 |
| `boards/s3_216_afe.c` | 板侧 AEC（两板共用）：ES7210 TDM 主麦 + MIC3 回采 + 独立 `esp_aec`，输出消回声单声道 + `echo_cancelled` | `muse_board_t.mic_read/echo_cancelled` |
| `boards/board_waveshare_s3_216.c` | 216 板文件（上游已有，产品改动） | CO5300/AXP2101/PCF85063/KEY3/BOOT |
| `boards/board_aidol_p4.c` / `aidol_power.c` / `aidol_audio.h` | AIDOL 板文件 + CW2015 电源（含 gauge_init）+ 音频引脚 + 马达 GPIO46 | JD9855/CST816S/ES7210/ES8311/C6 hosted |
| `boards/pcf85063.c` | 216 RTC 驱动 | 共享 I2C 总线 |
| `muse_lang.c` / `muse_ui_scale.h` / `fonts/` | 运行时中英（CN/EN only）+ 统一字阶（16/20/28）+ CJK 子集字库 | UI 全覆盖 |
| `components/muse_restart/muse_bootguard.c` | SAFE/bootguard：崩溃循环 → SAFE/ROM 下载；手动按键入口；SAFE 保留 BLE 配网与换绑命令 | `app_main` 首件事 |
| `muse_local_test.c` | 本地测试台（`MUSE_LOCAL_TEST` 门控，release 不开）：`>aec_cal`/`>ux_state` 等 | 标定与离线验证 |

**修改的现有上游文件**（产品改动点，最小化）：`muse_input.c`（按键派发接 key_roles、talk 与亮屏解耦）、`muse_voice.c`（起始音门控、duplex 门、管线加固）、`muse_chat_session.cpp`（按句切分送 TTS、首次告知门、全文保留）、`muse_ui.c`（状态栏/控制栏集成、字幕持久、头像状态）、`muse_settings.c/.h`（新设置键）、`muse_state.h/.c`（正交状态位）、`muse_audio.c`（DMA 探针/TDM）、`main/ota.c`（低电暂缓 + 回滚告知）、`main/https_redirect.c`（HTTPS 重定向统一环）。

### 2.3 FR 追溯表（18/18）
| FR | 模块/文件 | 实现 approach | 期 |
|---|---|---|---|
| FR-01 语音回复双模式 | `muse_tts_edge.c`+`muse_tts_policy.c`+`muse_tts_key.c`+`muse_tts_azure.c`；上游 provider 缝；`muse_chat_session.cpp` 按句切分；模式 A `CONFIG_MUSE_REALTIME_VOICE` | B：provider 流式 MP3→minimp3→扬声器，首句优先，TTS 不可用回落字幕；键控鉴权 + 3 次失败自动切备用；A：Wi-Fi `/voice/realtime`；AUTO 试探 404 回退 + 首次告知 + 手动覆盖（§4.2/§8） | 一（A/B 均一期） |
| FR-02 开始说话提示音 | `muse_press_gate.c`+`muse_feedback.c`+`muse_voice.c` | 开麦前播完上升短音；浅睡唤醒→提示→开麦门（§4.1） | 一 |
| FR-03 回复字幕持久显示 | `muse_ui.c`+`muse_chat_session.cpp` | 字幕不自动消失；全文保留 + 溢出报告；本地音频重播已移除（§4.6） | 一 |
| FR-04 每状态反馈 | `muse_feedback.c` | 契约表引擎 + Silent/DND + 能力兜底梯 + 未读标记（§5.3） | 一亮屏/二灭屏 |
| FR-05 三形态 + 显示自动管理 | `muse_display_fsm.c`+`muse_ui.c` | 深度三级 × 显示电源三态；升级显式/降级自动；AMOLED 防烧屏；quiet-turn（§5.2） | 一亮屏/二灭屏 |
| FR-06 唤醒一致 | `muse_key_roles.c`+板 `poll_buttons/wait_buttons` | 主键唤醒可说话；216 BOOT 可唤醒、PWR 不可唤醒须说明；IMU 抬腕 216 移植（§3.4） | 一（IMU 二） |
| FR-07 电池管理 | `muse_battery_policy.c`+`muse_battery.c`+板 `power_off` + `muse_charge_limit.c`+`muse_pmu_charge_enable`+板 `charge_enable`+`muse_settings_product.c` | 15%/10% 两档 + `shutdown_mv` 连续读数关机 + 充电重新武装；216 真关机/AIDOL 深睡+定时复检（RTC 看门狗监督）（§7.1）。216 充电保护 REG18[1] 读-改-写+读回；回差/确认/停留/失效安全/充满兜底；设置立即生效；AIDOL NULL 隐藏（§7.4） | 一（带电池台架延后） |
| FR-08 通知 + 连接可靠 | `muse_notify.c`（二期）+云侧缓存取回 | 晚到回复进通知列表；未读指示；打盹醒后取回不丢不重（§8.4） | 二 |
| FR-09 错误恢复引导 | `muse_recovery.c`+`muse_ui.c`+`muse_bootguard.c` | 错误分类→提示+恢复；面板故障；SAFE 换绑/重配网；降级模式 LVGL 锁（§5.3/§5.5） | 一 |
| FR-10 更新失败处理 | `main/ota.c`+`muse_recovery.c` | 低电暂缓 + 重试入口 + 双槽回滚告知（§9.2） | 一 |
| FR-11 配网失败恢复 | 配网流程 + `muse_recovery.c` + §8.7 | 超时/配对码/密码错分类提示；互联网可达性检测（Portal 明示+MAC）；单手机顺序配网；BLE 主路（SoftAP 加固完、宏关）；凭据持久化 | 一 |
| FR-12 离线回合处理 | `muse_resend.c`+`muse_voice.c` PSRAM 队列 | 入队成功才提示待发；补发可感知；诚实「可能已发送」；仅 RAM 重启即丢（§8.5） | 一 |
| FR-13 设置分组 | `muse_settings_product.c`+`muse_settings.c`+`muse_lang.c` | 五分组 + NVS；CN/EN；24h+UTC+8；护眼暖色；音色目录（友好名）；TTS key/备用行；系统组「电池与充电」子页（216）；圆屏适配（§6.3） | 一 |
| FR-14 状态显示 | `muse_status_bar.c`+`muse_wifi_icon.h`+`muse_clock.c`+板 `read_power`+`pcf85063.c`/`aidol_power.c` | 电量图标+NN%（未知中性空轮廓）+充电态（AIDOL 未知）；Wi-Fi 三态（离线带斜杠）；NTP+RTC/软件计时；无效显未知；待机时钟（§7） | 一（待机时钟二） |
| FR-15 控制与设置导航 | `muse_control_ui.c`+`muse_key_roles.c` | 状态栏+下滑控制栏+边缘调音量+返回路径+超时灭屏（§6） | 一亮屏/二灭屏音量 |
| FR-16 音量/亮度边界调节 | `muse_control_ui.c`+`muse_settings.c`+板 `set_brightness`/codec 音量 | 即时生效+边界保护+边界反馈+延迟写 NVS；默认亮度 216 70%/AIDOL 50%（§6.2） | 一 |
| FR-17 连续对话 | `muse_voice.c` duplex 路径 + 板侧 AEC + 能力门 | 模式 A + `echo_cancelled` 就绪才提供；云端 VAD；单击/超时/静音退出（§4.5） | 二 |
| FR-18 回复后收听窗 | `muse_voice.c` 窗子态 + `muse_feedback.c` | 回复结束后开麦短窗，窗内不出声故无需 AEC；可见+可听指示；opt-in 默认关（§4.5） | 二 |

## 3. 板级抽象与移植

### 3.1 `muse_board_t` 钩子映射
钩子定义在 `muse_board.h`。NULL = 无此能力，共享核降级。**钩子组合按契约填**：有扬声器且自读麦的板（本产品两板）由 `audio_init` 返回扬声器（麦 codec NULL）+ 设 `mic_read`，`mic_init/mic_power` 留 NULL（有 `mic_init` 的板无扬声器）。

| 钩子/字段 | 216 | AIDOL |
|---|---|---|
| `init` | I2C + KEY3/BOOT + AXP2101 轨管理 | DSI PHY LDO（通道 3，2500mV）+ 各 I2C 总线 + 电源锁存保持 |
| `display_start` | CO5300 QSPI 480×480，`muse_lcd_bands` 内部 DMA 带 | JD9855 MIPI DSI 360×360 圆屏，1 数据 lane，DPI 时序 |
| `set_brightness` | CO5300 命令 0x51 | 背光 LEDC，GPIO26（10-bit PWM） |
| `panel_sleep`/`display_pause` | SLPIN/SLPOUT；LVGL 停 + CST9220 触摸深睡 | 无 `panel_sleep`；有 `display_pause`：灭屏进真实浅睡，DSI PHY 无浅睡保持 → 暂停拆整条显示链、恢复重建重画 |
| `audio_init` | ES8311 扬声器 + ES7210 麦克风（BSP） | ES8311 + ES7210，I2S MCLK13/WS10/BCLK12/DIN11/DOUT9，功放使能 GPIO21 |
| `mic_read` | `s3_216_afe_mic_read`（板侧 AEC 消回声单声道） | `s3_216_afe_mic_read`（共用） |
| `echo_cancelled` | `s3_216_afe_echo_cancelled`（AEC 就绪置位） | `s3_216_afe_echo_cancelled`（共用） |
| `poll_buttons`/`wait_buttons` | KEY3 GPIO18 + BOOT GPIO0 + PMU 键 I2C 轮询；PWR 退出说话（不映射说话） | 仅 BOOT GPIO47（mode 键） |
| `read_power` | `muse_pmu_read_power`（AXP2101，电量+充电态） | `aidol_power_read`（CW2015，电压/SOC；**无充电状态线**） |
| `charged` | `MUSE_CHARGED_DONE`（AXP2101 充满信号） | 无（充电态显「未知」） |
| `power_off` | `muse_pmu_power_off`（AXP2101 真关机） | `sleep_board`→`aidol_power_off`（安全停服+深睡；低电定时复检受 RTC 看门狗监督；非真关机） |
| `charge_enable` | `muse_pmu_charge_enable`（AXP2101 REG18[1] 读-改-写+读回校验，只动使能位） | **NULL**（TP4057 自主充电，无控制线；充电保护设置隐藏） |
| `buzz` | **NULL**（无马达） | **GPIO46 已接线**（SS8050 低边开关，active high；开/关两态，无力度控制） |
| `motion_enable`/`motion_read` | 第二期：QMI8658 移植 | **NULL**（无 IMU） |
| `round` / `oled` | false / true（AMOLED，深色主题默认） | **true**（圆屏安全区）/ false（LCD） |
| `touch` / `touch_talk` | true（CST9220 单点） | true（CST816S 单点）/ true（屏幕麦克风图标） |

### 3.2 216 移植项
板文件上游已有，显示/触摸/电源/按键/音频驱动开箱（硬件档案：[boards/216.md](boards/216.md)）。本产品改动：
1. **PWR 退出说话映射**：PWR 只作电源键，删除 PWR→TALK 合并逻辑，保留 PMU 键轮询用于「按住说话时禁止 PWR 关机」互锁。PWR 不能从浅睡唤醒（PMU IRQ 未接），须向用户说明（FR-06）。
2. **MIC3 回声参考路由（全双工 AEC）**：ES8311 功放前 OUTP/OUTN 经衰减网络接 ES7210 MIC3P/N；MIC4 悬空/预留。`boards/s3_216_afe.c` 把 ES7210 切 TDM 四槽（槽序 MIC1/MIC3/MIC2/MIC4），取主麦槽 + 回采槽 1，经独立 `esp_aec` 输出消回声单声道并置 `echo_cancelled`。增益从头标定（§11.3）。
3. **lazy-AEC**：配网期（link ≤ CONFIRM）`audio_init` 返回 `ESP_ERR_NO_MEM`，把约 28KiB 内部 DMA 留给头像解码；`ensure_open` 在配网后首次语音读写时重试初始化。bench/localtest 构建保留 boot 音频供自检与标定。
4. **RTC 驱动**：PCF85063 在共享 I2C 总线（0x51），`boards/pcf85063.c`；备份电源轨有效时保持走时。
5. **IMU 抬腕移植（第二期）**：QMI8658 驱动在但锁其它板；移植 = 216 板钩子 + 解除 Kconfig 板锁 + 唤醒功耗预算。
6. **低电关机阈值**：`battery_shutdown_mv` 先测电池再设（§7.1）。
7. **lazy-BLE**：216 加入 lazy-BLE 白名单（#364），配网后释放 BLE 控制器回收约 41K 内部 DMA；helper 栈入 PSRAM（#384）。重配网走 reboot 或软停，绝不原地 re-init（连续块已碎片化）。
8. **充电保护接线（FR-07）**：`.charge_enable = muse_pmu_charge_enable`；输入任务现成 2s/10s 电源读数路径喂 `muse_charge_limit` 状态机（无新任务）；启动在首个有效读数后按设置施加（§7.4）。

### 3.3 AIDOL 板文件
上游无此板，`boards/board_aidol_p4.c` + `aidol_power.c` + `aidol_audio.h`。公开硬件规格见 [`esp32/devices/aidol-p4.md`](../esp32/devices/aidol-p4.md) 与 [boards/aidol.md](boards/aidol.md)；板支持是本 fork 的自有实现。

| 项 | 设计 |
|---|---|
| SoC/平台 | ESP32-P4 v1.3（**360MHz 上限**，400MHz clk_init 失败）+ 32MB 封装内 PSRAM + 32MB flash；Wi-Fi/BLE 经 ESP32-C6 ESP-Hosted SDIO（slot 1，4-bit 40MHz）；**host 2.12.13 ↔ slave 2.12.8 握手已验证**；DMA reserve 推迟到 app_main（P4 rev<v3 早期堆时序不足）；hosted SDIO mempool 放 PSRAM |
| 显示 | JD9855 1.8″ 360×360 MIPI DSI 圆屏，1 lane，RST GPIO24，初始化表 51 条（含 gamma）已上板验证；`round=true`，UI 走圆屏安全区（§6.1）；RGB565 |
| 触摸 | CST816S，独立 I2C（SDA29/SCL30，INT28，RST27） |
| 音频 | ES7210 四通道麦 ADC + ES8311 DAC + NS4150B 功放（PA GPIO21）；音频 I2C SDA7/SCL8；I2S MCLK13/WS10/BCLK12/DIN11/DOUT9；TDM 槽序 MIC1/MIC3/MIC2/MIC4，MIC3 = 功放前电回采 |
| 采样率 | Muse 原生 16kHz；先试 codec 直跑 16kHz，不行板侧 24k→16k 重采样（回采与主麦同率对齐） |
| 电量计 | CW2015（0x62，LP_I2C0 GPIO2/3）。读 VCELL+SOC；**无 VBUS/充电状态线接到 P4** → 充电态不可读，显「未知」。**gauge_init 已实现**（唤醒 → 写 64 字节 BATINFO 电池 profile → quick-start；电量计上电休眠、未写 profile 时读零——初始化修复已落，宿主测试覆盖，**上机复验待做**）；读失败有限频 `ESP_LOGW`，状态栏中性空轮廓如实显未知。I2C 分配：codec=I2C0（7/8）、触摸=I2C1（29/30）、CW2015=LP_I2C0（2/3），三控制器各司其职避免总线冲突 |
| 马达 | GPIO46→SS8050 低边开关→马达；`buzz` 钩子**已接线**（开/关两态，boot 下拉保持关） |
| 按键 | 唯一软件可读键 BOOT GPIO47（mode 键）→ 主交互键；另一颗接 EC190707 电源锁存（硬件长按开关机，不进 GPIO）；屏幕另有麦克风触摸图标（`touch_talk`） |
| 电源 | TP4057 充电 + 双 TLV62569 DCDC + EC190707 锁存；无 AXP2101。TP4057 独立线性充电芯片，**无使能控制线接 P4**，插电即自主充满 → `charge_enable=NULL`，充电保护（FR-07）设置隐藏。`power_off=sleep_board`：安全停服+深睡；低电（≤`AIDOL_POWER_LOW_MV`）走 `wait_for_charge`（深睡 + 120s 定时唤醒复检，**RTC 看门狗监督复检不卡死**），充电恢复（≥`AIDOL_POWER_WAKE_MV`）后继续；`aidol_power_preflight` 开机低电预检 |
| SD | SDMMC slot 0 四线（CLK43/CMD44/D0–D3=39–42），与 ESP-Hosted slot 1 不冲突 |
| 板侧 AEC | 共用 `boards/s3_216_afe.c`（独立 `esp_aec` + MIC3 硬件回采）；27dB 回采增益起点，实物复测后采纳 |
| flash 配置 | **按 32MB 设**；分区表 `partitions_aidol_p4.csv`（双 8MiB OTA 槽，§9.2） |

**USB 刷机通路**：USB-C → CH340X USB-UART 桥 → P4 UART0（GPIO37/38）；RTS/DTR 自动复位进下载模式。esptool 经 CH340 串口刷；ESP32-P4 mask ROM 可恢复，不会硬砖。板无 secure boot/flash encryption/anti-rollback 锁。刷前只读预检 + 全备份（32MB）。
**bring-up 已完成**（统一固件首次上板全链路 0 panic：C6 hosted 握手、Wi-Fi 扫描、BLE 广播、JD9855 UI、CST816S 触摸、ES7210/ES8311 + MIC3 AEC ready、CW2015 电量预检、状态栏电池+时钟）。**bring-up ≠ 配网完成**：交互式验证（配网/通话/AEC 标定/低电/CW2015 复验）属剩余待办（§12）。

### 3.4 三个抽象键角色 → 板映射
| 抽象角色 | 216 | AIDOL |
|---|---|---|
| 主交互键 | KEY3（GPIO18）：按住说话/单击打断/唤醒；模式 A 单击发起通话 | mode 键（BOOT GPIO47）：同左；**未配网长按=进配网，已配网长按=说话** |
| 电源键 | PWR：只接 AXP2101，硬件长按关机，不经软件；不能唤醒浅睡 | power 键：EC190707 硬件长按开关机，软件读不到 |
| 辅助键 | BOOT（GPIO0）：短按浅睡、双击重新配网、长按 1.5s 进设置 | 无：设置/重新配网走控制栏；浅睡走自动超时 + 控制栏「休眠」图标 |

能力门控汇总：`buzz` 216 NULL / AIDOL 已接线；`power_off` 216 真关机 / AIDOL 深睡（§7.1）；`charge_enable=NULL` → 无充电保护设置（AIDOL，§7.4）；`motion_*=NULL` → 无抬腕设置（AIDOL）；`echo_cancelled` NULL/false → 半双工、无连续对话（AEC 就绪前）。

## 4. 音频管线

### 4.1 PTT 录音上行（模式 B）
按住主键 → `muse_voice.c` 录音（16kHz 单声道）→ 聊天会话上行 dictation → 松手半闭流 → **云端原生 ASR 转写** → `POST /chat/stream` → 回复文字经 `text_append` 增量流回。关键参数：`HOLD_MS 250`（短于 250ms 是轻按，不发起回合）；`PRE_CHUNKS 20` = 400ms 预滚（从按下前环形缓冲补齐按住阈值前的音频，首词不丢）。

**起始提示音门控（FR-02，`muse_press_gate.c`）**：按下 → 即时准备反馈（视觉环亮，<0.1s；**准备灯 ≠ 已开麦**）→ 播上升短音（~120ms，`muse_audio_chirp(1)`）→ 音毕开麦。**五时点分开记录**：按下、准备反馈、音毕、首个有效采样、手势确认（250ms 判定）。「<0.1s 在听」指准备反馈，实际开麦 = 音毕之后。提示音播放期间上行尚未开麦，提示音不进上行、无回声混入；400ms 预滚只取按下前音频，不含提示音段。**浅睡首词保护**：浅睡时 codec 断电，唤醒那次按键走「唤醒 → 等 codec 上电 → 提示音 → 开麦」序列，醒后仍按住才继续录音。
**空输入/过短按住**：<250ms = 轻按不发起；≥250ms 无语音 → 云端空转写 → 非错误档友好提示「没听清，请按住再说」；连续 2 次空输入 → 提示后回待机。No Input/No Match 由云端判定。

### 4.2 TTS 双模式
产品契约与选型理由见 [design/tts.md](design/tts.md)；本节是实现细节。

**模式 B（可打断回合，核心）**：外部 TTS provider → 流式 MP3（Edge TTS 24kHz 单声道 48kbps）→ minimp3 解码 + 重采样 16kHz 单声道 → 扬声器。provider 接口用上游 PR 828 `muse_tts_provider_t`（start/read/state/cancel）：

| 接口 | 语义 | 实现要点（`muse_tts_edge.c`） |
|---|---|---|
| `start(text)` | 开始合成该文字（UTF-8 拷贝）；false = 转静默文字 | 建 WSS 请求；文本入队即返回，不阻塞 |
| `read(buf,len)` | 取已到达 MP3 字节；0 = 暂无 | 从 WSS 接收环非阻塞拷出 |
| `state()` | 当前请求状态；DONE/FAILED 后 read 0 即结束 | 连接/流状态机 |
| `cancel()` | 丢弃在途请求（打断/回合结束） | 关 WSS 流、清缓冲，幂等 |

**注册经策略层**：`muse_tts_policy_init()`（启动时一次，会话开始前）把策略包装 provider 注册进 `muse_tts_set_provider()`，会话只认识策略包装；策略按当前服务商名把 start/read/state/cancel 分发给活跃条目。**服务商注册表**（最多 4 家，Edge 内置默认；**Azure 为编译门控第二服务商，`CONFIG_MUSE_TTS_AZURE` 默认关**）：每家注册 name/显示名/ops/音色 setter/编译期音色目录（`muse_tts_voice_t`：id + 友好名 + 语言区域）；设置页列**当前服务商**的目录，切换服务商时目录外的已存音色重置为默认（""）。策略编译门 `CONFIG_MUSE_TTS_POLICY`（由 Edge 等 provider `select`），与 Edge 解耦——Edge 只是注册服务商之一，首次告知文案用服务商显示名。

**键控鉴权与自动切备用（已实现）**：
- `muse_tts_key.c`：键控服务商凭据存 NVS（命名空间 `muse_tts_key`），经配网命令下发（`tts.key`/`tts.region`）或设置页输入/清除；解析不改值缓冲；无日志泄漏。
- 自动切备用：连续 `MUSE_TTS_FALLBACK_FAILS`（=3）次合成失败（start 被拒或请求 FAILED）→ `muse_tts_policy_set_fallback()` 切到**已持久化的备用服务商**，继承主服务商授权；成功合成清零失败计数；**手动选择服务商清除自动切换**。设置页有备用服务商行。
- TTFB 超预算自动切备用**尚未实现**（当前触发器是失败计数，不是时延）。

编号管线：
1. 回复文字增量到达（`text_append`）。
2. **按句切分**（`muse_chat_session.cpp`）：遇句末标点（。！？!?；;）或换行切句；首句立即送 `start()`；后续句流水线。短句合并防韵律碎（≥8 字或等待 ≤300ms，待标定）。
3. provider 流式返回 MP3 块；预缓冲首块防卡顿；有界按句队列、取消世代防陈旧字节。
4. minimp3 边收边解码边播。**Edge TTS 仅输出 24kHz 单声道 MP3**（`audio-24khz-48kbitrate-mono-mp3`，16kHz 格式与 raw PCM 被服务端静默拒绝）→ 会话既有任意率→16kHz 重采样。**DRM 硬门槛**：WSS 需 `Sec-MS-GEC` v2 令牌 = `CS64(16hex)-SHA256(64hex)`（改造版 SHA-256，`muse_tts_drm.c` 逐位移植，host 对照一致）；时钟容差 ±5 分钟 → **NTP 校时必需**；403 回拨时钟重试一次后回落字幕。真流式（首块 ~1.5s，SentenceBoundary 随音频到达，首句优先天然成立）。
5. 任意时刻单击取消：`muse_chat_turn_cancel()` → `tts_cancel()` → provider `cancel()`。

**管线加固（已实现）**：扬声器关闭/静音时回复**纯文字，不发起 TTS 请求也不取 MP3**；speaking 时长上限对活跃播放豁免 + 停滞看门狗；回复全文保留、超长溢出有报告；Edge 接收环背压 + 进度看门狗防卡死。

**TTS 不可用回落字幕**：合成失败/未授权/无网络时保留文字，提示语音不可用 + 重试办法（FR-09）。**首次告知门**（`muse_tts_policy_ack_notice`）：未确认前零外发；换服务商重新武装。

**模式 A（账号门控，第一期）**：`CONFIG_MUSE_REALTIME_VOICE`，`POST /voice/realtime?call_id=ID`（NDJSON 双向，`muse_voice_call.cpp`）。手势：轻按发起、通话中再按挂断、按住发语音留言。产品级预拨指示 + 双击判定窗见 §5.4。通话 idle/时长限制 UX 须呈现。全双工经 `echo_cancelled` 缝（§4.4）。**联网验收前必须验证 issue 508（下行全零 PCM）**。不采用 BLE 中继（手机 App 作客户端，非独立终端路径）。

### 4.3 AEC：MIC3 硬件回声参考 + 独立 esp_aec（全双工）
**决定路径**：两板共用 `boards/s3_216_afe.c`——ES7210 TDM 四槽硬件回采（主麦槽 + MIC3 回采槽 1）+ **独立 `esp_aec`**（`aec_create_from_config`/`aec_process`/`aec_destroy`，`AEC_MODE_FD_LOW_COST`，`filter_length=4`，mic/ref/out 各 1 路，16kHz）。参考 = **同步硬件回采（MIC3）**，不是数字播放参考。**不用完整 esp-sr AFE**——AFE 路径把模型加载与卷积代码（esp-dl/dl_lib，约 2.25MiB）整体拉进固件，关功能开关也省不掉；独立 `esp_aec` 去掉 `afe_config_init` 与模型加载。回归门 `tests/test_mic3_release.py`（配置 + 源码 + map 三层：含 `aec_process`、不含 `afe_config_init`/esp-dl/wakenet）。

| 级 | 能力 | 路径 | 期 |
|---|---|---|---|
| 保底 | 按键打断（零 DSP） | `muse_voice.c` 取消，两板已实现 | 一 |
| 目标 | 硬件回采 AEC 语音插话（全双工） | ES7210 MIC3 TDM + 独立 `esp_aec` → 置 `echo_cancelled`；216 从头标定，AIDOL 27dB 起点复测 | 一 |

**半双工回退**：AEC 初始化失败（DMA 不足等）→ 板回退 BSP 双麦路径（半双工）+ 按键打断，不崩溃。`CONFIG_MUSE_216_AEC_FRONTEND=y`（两板 release；模块名含 216 但 AIDOL 也选，去 216 命名属后续整理项）。
双麦组合：两板音频前端等价（ES7210 MIC1+MIC2 双麦 + MIC3 硬件回声参考 + ES8311 + NS4150B；MIC4 悬空）。MR（1 麦+1 参考）= AEC 全双工最稳。

### 4.4 `echo_cancelled` 架构缝（AEC 封板侧）
上游 PR 792 把缝建好，共享核不改：
1. 板级 `mic_read` 返回消回声单声道；AEC 就绪并验证后置 `muse_board_t.echo_cancelled` 返回 true。
2. 共享语音循环自动判全双工：`duplex = !ptt && echo_cancelled && echo_cancelled()`（`muse_voice.c`）。
3. 插话经 `muse_voice_call_barge_in()`：取消在途回复 + 冲刷播放。
4. 收敛门：新回复起播后消回声器收敛首段仍可能漏回声，上游用收敛窗后才开麦；上行衰减门 `muse_voice_set_duplex_gate()`（默认关）可选。插话参数：有效打断切断 <200ms、起播宽限 300–500ms 防尾音误触（待标定 C-04）；误打断自动续播、附和词过滤依赖云端能力（云侧待确认）。
5. 上游 harness 场景 83–84 已验证此路径；板级 wiring + 硬件在环标定是本 fork 的工作。

### 4.5 FR-17 连续对话 vs FR-18 回复后收听窗
| | FR-17 连续对话 | FR-18 回复后收听窗 |
|---|---|---|
| 开麦时机 | 设备说话期间也开麦（全双工） | 仅回复播放结束后开短窗（窗内不出声） |
| AEC | **必须**（就绪逐板验证） | **不需要** |
| 依赖模式 | 模式 A 免提通话 | 模式 B 即可 |
| 进入 | 控制栏图标 + 设置开关；语音请求经云命令；唤醒词若开启 | 设置 opt-in（默认关）；回复结束自动开窗 |
| 退出/关闭 | 单击主键；无人说话超时（提议 30s，待标定）；设静音即退出 | 超时无人说话自动关（窗长提议 5s 起步，待标定）；单击关窗 |
| 指示 | 聆听/说话态随 VAD 切换 | 复用聆听起始上升短音 + 聆听视觉 |
| 门控 | 缺模式 A 或缺 AEC → 隐藏/灰置 | 静音或麦克风关闭 → 不启用 |

实现：FR-17 走上游 duplex 路径（§4.4），能力门判定可用性；FR-18 在 `muse_voice.c` SPEAKING→IDLE 转移后插入收听窗子态（`muse_state.h` 新标志位，回合态枚举不动），窗内上行经 dictation、云端 VAD 判停。**FR-18 独立任务，验收不依赖 FR-17/模式 A/AEC**。上游 PR 269 已关闭未合并，仅参考。

### 4.6 打断
- **单击打断（保底）**：回复播放中单击主键 → 立即取消回合（`muse_chat_turn_cancel()` + provider `cancel()` + 音频冲刷）。按住才开始新一句。
- **语音插话（全双工 AEC）**：回复播放中开口 → barge-in 取消在途回复 + 开始新一句（§4.3/§4.4）。
- **字幕持久**：回复字幕不自动消失（FR-03）。
- **本地音频重播已移除**：双击重播缓存音频不再设计（`MUSE_REPLAY=n`）；无对应音频时不播旧回复。
- **重播 vs 重问**：对设备说「再说一遍」= 新云端回合（可能换措辞），设备无本地语音命令识别拦不下。

### 4.7 头像
- **默认毛绒土豆内置动效**：MAVPK01 打包（`muse_avatar_pack.c`，`MUSE_AVATAR_CLIPS=6` 格式上限）、tinyh264 解码（H.264 Constrained Baseline）、192×192、12fps、RGB565、纯黑底。**5 个状态短片**：IDLE 待机/配网、WAKING 唤醒、WORKING 工作、MAKING 制作、WAITING 等待（**dance/celebrate 已移除**）。生成器 `tools/gen_avatar_pack.py`，资源 `avatar/potato_pack.dat`，回归 `test_avatar_potato_pack.py`。
- **状态驱动**：头像随回合状态切换姿态（复用上游 `muse_presence_t`/强调色机制）。
- **账号头像 opt-in**：默认土豆；用户在设置开启「同步账号头像」后才同步（静态 WEBP，`main/avatar_sync.c`，缓存 `/files/.muse-avatar-v1/`），成功后切换 `MUSE_AVATAR_PERSONAL`。**默认与账号头像互斥播放**（`muse_avatar_select`/`muse_avatar_source`），同一时刻只有一个活跃；同步时 `muse_avatar_motion_yield` 让出解码器/PSRAM。
- **file-motion（216）**：`MUSE_AVATAR_FILE_MOTION=y`，内置动画包从 `/files/potato_pack.dat` 读取（不链接进 app，省约 254KB）；AIDOL 内嵌（files 分区未初始化）。
- **静帧兜底**：`potato_still` 192px 无条件保留，文件缺失/损坏时仍有头像。
- 自定义头像包/视频头像延后。

## 5. 交互状态机

### 5.1 状态分层
回合态复用上游枚举（`muse_state.h`）：`BOOT → IDLE ⇄ LISTENING → THINKING → SPEAKING → IDLE`；`ERROR`；`OFF`。产品在其上叠正交层：

| 层 | 取值 | 落点 |
|---|---|---|
| 回合态 | BOOT/IDLE/LISTENING/THINKING/SPEAKING/ERROR/OFF | 现有 `muse_mode_t` |
| 显示电源态 | RENDER（连续 flush）/ HOLD（刷一帧自保持）/ OFF（SLPIN） | `muse_display_fsm.c` |
| 睡眠深度 | awake / screen-sleep（触摸可醒）/ light-sleep+打盹（触摸死、Wi-Fi 断）/ deep-sleep（216 电池长静息，按键唤醒=重启；AIDOL 无空闲深睡） | `muse_state_asleep` + `muse_deepsleep.h` |
| 回合归属 | `own_turn`（用户发起的回合保持本回合亮屏） | `muse_state_set_own_turn` |
| quiet-turn | 灭屏交互中：显示 OFF + 音频活跃（第二期） | 新标志 |
| 收听窗 | FR-18 窗开/关（第二期） | 新标志 |
| link 态 | UNPAIRED/PAIRING/CONFIRM/CONNECTING/ONLINE/OFFLINE/ERROR | 现有配网/连接状态机 |
| presence | UNKNOWN/IDLE/BUSY/APPROVAL/NO_CREDITS | 现有 `muse_presence_t` |
| 未读 | 计数（第二期） | `muse_notify.c` |

「灭屏」≠「浅睡 idle」：灭屏交互是「显示关 + 音频活跃」，回合间隙才浅睡。深度三级与显示状态机的产品模型见 [design/interaction-modes.md](design/interaction-modes.md)。

### 5.2 三级交互深度 + 显示自动管理
深度三级（L0 eyes-free / L1 头像静态 / L2 完整亮屏）是用户抽象；`muse_display_fsm.c` 用一个状态机管显示电源态 × 交互态。**一期只交付 L2**：默认深度取值恒为完整界面（`muse_settings_product_default_depth()` 返回完整界面），「唤醒时显示」设置行隐藏，L0/L1 随二期灭屏旅程回归（eyes-free 以程序化动态眼睛锚点重做）。
- **升级显式**：触摸可响应的屏幕，或模式 B 亮屏待机单击主键 → L2（RENDER）。浅睡按键先唤醒。
- **降级自动**：无操作超时逐级降（L2 空闲 → L1 HOLD 静态头像 → L0 OFF + 浅睡）。自动灭屏超时在设置可调（FR-13）；数值待标定。
- **AMOLED 防烧屏（216）**：默认亮度 70%（`FSM_BRIGHT_DEFAULT`）；静态画面像素周期微移（`SHIFT_PX`/`SHIFT_PERIOD_S`）；闲置自动降亮（`DIM_LEAD_S`）；超时灭屏。AIDOL LCD 无烧屏风险。
- **quiet-turn（第二期）**：灭屏交互开关开启时，灭屏按住主键 → 设备醒、屏不亮，音频 + 兜底梯反馈走完整回合。
- 无模式指示器、无切换仪式；硬要求是每状态可感知（§5.3）。
- L1 静态保持（216 AMOLED）：DISPON 自保持一帧 + CPU 停 flush；AIDOL LCD 无自保持，L1 = 背光低亮 + 停 flush，功耗逐板测。
- **降级模式硬化（已实现）**：音频/显示部分失效的降级态下，非 LVGL 任务访问 LVGL 一律拿显示锁（跨任务锁审计落地，回归 `test_degraded_lvgl_lock.py`）。

### 5.3 反馈契约引擎
契约表唯一 home：[design/feedback-contract.md](design/feedback-contract.md)。`muse_feedback.c` 实现：
- **earcon 合成**：复用 SDK chirp（`muse_audio_chirp`）。起始上升 ~120ms、回复到达轻柔双音、错误低沉 ~200ms、边界顶/底音高区分、需输入 chime。全部 <200ms、非语音。
- **通道选择（能力门控兜底梯）**：声音让位后依次——振动可用且开启（`buzz` 非 NULL）→ 振动；无马达或振动关 → 一次极短低亮闪帧；亮屏可读 → 文字兜底。
- **Silent（含回复音量 0）**：抑制 TTS 与提示音，回复转文字（silent paced 路径；扬声器关不发 TTS 请求）。`muse_feedback_silent()` 为有效静音态权威 getter（控制栏 Mute 与设置 Silent 共用，读数一致）。
- **DND**：只抑制 ambient 通知声音；用户主动回合的回复不受抑制。
- **故障态**：闪帧不可用（面板故障）归 FR-09 错误路径。关机反馈有中文文案。
- **未读（第二期）**：Silent + 振动关时被错过的 ambient 事件记未读，亮屏状态栏未读指示。

### 5.4 按键语义按状态 + 双击判定窗
按键语义权威表在 PRD §5.4；本 SPEC 定义派发机制（`muse_key_roles.c`）。
**双击判定窗（提议 300ms，待标定）**：按住 ≥250ms（`HOLD_MS`）= TALK_HOLD，立即派发不等窗；轻按释放后等窗：窗内第二击 = DOUBLE，否则 SINGLE。单击与双击语义不同的状态（待机）单击经窗后派发；语义相同的状态（思考中单击=取消）立即派发。**双击重播已移除**：DOUBLE 仅在未配网待机 = 重新配网，其余状态无重播语义。

| 设备状态 | 单击主键 | 按住主键 |
|---|---|---|
| 待机（亮屏，已配网） | 模式 B 升 L2；模式 A 有预拨指示时发起通话（经双击窗后派发） | 开始说话 |
| 待机（未配网） | 进配网引导 | AIDOL 长按进配网 |
| 浅睡 | 唤醒 | 唤醒并保持按住则继续说话 |
| 聆听中 | —（按住进行中） | 说话，松手发送 |
| 思考中 | 取消本回合（立即） | 取消并开始新一句 |
| 回复播放中 | 打断回复（L0 取消） | 打断并开始新一句 |
| 模式 A 通话中 | 挂断 | 发送语音留言 |
| 设置/控制栏中 | 返回待机 | 开始说话（退出设置） |
| 连续对话中（二） | 结束回待机 | 待定义 |
| 回复后收听窗中（二） | 关窗回待机 | 开始新一句（关窗） |

**模式 A 拨号防误拨**：待机可通话时屏幕显示预拨指示（通话图标 + 文字），单击在双击判定窗结束后才拨出；窗内第二击不拨号。AUTO 试探只在用户单击后发生，不后台试拨。
**216 灭屏调音量按键组合（第二期）**：灭屏且灭屏交互开启时，长按 BOOT ≥600ms 进音量窗（短音确认）；窗内 KEY3 单击 = +6%、双击 = −6%；松开 BOOT 或 3s 无操作退出。亮屏态 BOOT 长按 1.5s = 进设置，两态互斥。AIDOL 单键无组合，灭屏调音量走语音命令（云端下发，§8.3）。

### 5.5 SAFE 模式与物理恢复
`components/muse_restart/muse_bootguard.c`：`muse_bootguard_begin()` 是 `app_main` 第一件事，决定 NORMAL/SAFE/DOWNLOAD（`CONFIG_MUSE_BOOTGUARD`）。
- **进入**：崩溃/失败启动循环自动进入 SAFE（USB host 在则进 ROM 下载模式）；**手动**：上电 3s 内按住主键（216 KEY3）持续 10s（UI 死掉也可用）。
- **SAFE 做什么**：跳过 `board->init`，改跑 `safe_init`——无 Muse UI/音频/输入；**保留** Link setup（BLE 配网）、musegadgets BLE（token proof、Nordic UART console）、BLE 固件更新。SAFE 永不服务 Muse。
- **恢复白名单**：`device.list_vms/set_vm/reset_vm/unpair` 保留 → 可换绑/重配网，无需刷机；其余 Link 命令在 SAFE 下拒绝。
- **退出**：SAFE 内 5s 长按正常重启。
- **正常路径**：设置网络组「重新配网」+ 系统组「恢复出厂」（二次确认）。SAFE 是故障兜底，与正常入口互补。

## 6. 控制与设置 UI

### 6.1 布局与导航
全部 LVGL 实现，`muse_control_ui.c` + `muse_settings_product.c` 集成进 `muse_ui.c` 顶层。视觉规则：纯黑底/石墨卡/薄荷强调/统一字阶 16-20-28（`muse_ui_scale.h`）/整行命中/二次确认。

| 元素 | 设计 |
|---|---|
| 状态栏（亮屏顶部常驻） | 电量图标+NN%（未知=中性灰空轮廓无数字、≤15% 红、充电闪电/充满满格）、时间（未校时「--:--」）、Wi-Fi 三态（已连接=强调色/连接中或失败=琥珀/离线或未配网=灰+对角斜杠，`muse_wifi_icon.h` 纯函数，斜杠用 `lv_line` 叠加不改字体）；`muse_vol_muted()` 为真时显示静音图标，否则在 `muse_voice_sound_playing()` 为真时显示扬声器，其余时间隐藏。麦克风监听图标仅唤醒词开启时出现（平时隐藏腾空间）；BLE 图标隐藏（仅配网用）；未读指示（二期）。216 方屏顶行 y=12 可用宽约 440px；AIDOL 圆屏顶弦 y=20 可用约 165px，间距收 4px、百分比紧凑字号防溢出。唤醒亮屏第一眼可见电量与时间 |
| 下滑控制栏 | 顶部下滑呼出：亮度滑条、回复音量滑条、静音/勿扰快捷开关、设置入口图标；AIDOL 另加「休眠」图标。调节即时生效 |
| 设置页 | 扩展既有框架；五分组（§6.3）；滚动/选中触觉反馈按 `buzz` 能力门控 |
| 返回/退出 | 任何页面短按主键回待机；触摸从边缘向内滑回上一级；无操作超时自动灭屏，灭屏前保存未落盘设置 |
| 手势识别 | 单点触摸。边缘带（提议 24px）内、初速度沿边缘竖直 = 调音量（仅回复播放中）；向内 = 返回。按初始方向向量区分，不互相误触 |
| 圆屏安全区（AIDOL） | `round=true`；360 圆屏顶部弦宽有限，状态栏收进中央弦区，滑条缩短/弧形，可点控件放内切圆安全区，四角不放控件；弧形滚动指示；组名圆屏 20px/方屏 28px；长详情行按弦宽省略/换行 |

### 6.2 音量 / 亮度边界调节 + 持久化（FR-16）
**回复音量**（控制栏、声音设置、播放中边缘上下滑调同一值，NVS `volume`）：
- 范围 0–100%，步进约 6%。0 = 静音，与 Silent 联动（回复转文字）。
- 最低非零档清晰可闻（C-07）；最高档不失真（C-08，防削顶）。
- 提示音音量独立（`earcon_vol`），设 0 仅关提示音；全局静音两者均无声。
- 调到顶/底给边界反馈（顶/底音高区分短音 + 振动可用且开启时加振动）；允许发声时按新音量试听。

**亮度**（NVS `bright`，板 `set_brightness`）：
- **默认按板：216 70%（`FSM_BRIGHT_DEFAULT`）/ AIDOL 50%**（板文件在设置读取前经 `muse_settings_set_brightness_default` 覆写；LCD 背光观感刺眼故降默认）。NVS `bright` 一旦用户调过即以用户值为准。最低档保持可读；最高 100%；固定步进；即时变化；边界反馈同音量。
- AMOLED 防烧屏归 §5.2。两板无环境光传感器，只手动调。

**护眼暖色（Display）**：连续暖色强度滑条 0–100，NVS `eye_care` u8（默认 0，关闭）。实现 = LVGL 系统层（top layer 之上）一片琥珀色（`0xFFB46B`）全屏覆盖，不透明度 0→~18%（`EYECARE_OPA_MAX 46/255`），统一暖化 UI 与头像（含设置本身）；单层混合、无需自行逐像素变换。拖动即时生效，松手落盘。两板通用。

**持久化**：调节即时生效；停止调节后超时写 NVS（提议 2s）；灭屏/浅睡前强制 flush 未落盘改动。写入完成后重启、断电不丢。

### 6.3 FR-13 五个设置分组
**首页 5 组**（最深 3 层；能力门控项无硬件/未编译整组隐藏；单一毁灭入口）。产品定义见 PRD FR-13（权威）；下表是实现落点（NVS 键为实现命名）。

| 组 | 项 | 实现 / NVS |
|---|---|---|
| 声音与语音 | 回复音量、语音回复模式（自动/标准语音/实时通话）、音色（列**当前服务商**目录，友好名+语言区域；切服务商目录外音色重置；服务商 >1 家才显示服务商行）、**API key / 备用服务商行**（键控服务商）、提示音量、全部静音、勿扰；第三方 TTS 首次授权卡（按服务商记） | `muse_tts_policy.c`+`muse_tts_key.c`；`volume`/`earcon_vol`/`silent`/`dnd`；模式/服务商/音色/能力缓存在 NVS `muse_tts`；key/region 在 NVS `muse_tts_key`。命名：Mode B→标准语音/Standard voice，Mode A→实时通话/Realtime call；账号未开通时实时通话项禁用并说明 |
| 显示 | 亮度、息屏时间、显示头像、同步账号头像（opt-in）、护眼暖色滑条；「唤醒时显示（完整界面/熄屏）」一行**一期隐藏**（默认深度恒为完整界面，见 §5.2） | `bright`/`sleep_s`/`avatar_en`/`acct_avatar`/`default_depth`/`eye_care`；`muse_display_fsm.c` 消费 |
| 网络 | 连接状态/已存网络/IP（只读）、Wi-Fi 管理（扫描/加入）、忘记所有网络（二次确认） | 现有配网框架；重新配网/恢复出厂统一收进系统组（去重） |
| 隐私 | 麦克风开关（开=拾音）、清除本地数据（二次确认） | `mic_off`；删除范围见下 |
| 系统 | 语言（自动/English/中文）、时区、24 小时制、**电池与充电**（仅 216，子页：保护开关+上限四档，§7.4）、关于（型号/固件/ESP-IDF/MAC + SAFE 恢复提示）、重启、关机（有 `power_off` 钩子）、恢复出厂（唯一全清入口） | `ui_lang`/`chg_prot`/`chg_limit`；时区与 12/24 制在 `muse_clock.c` NVS；关机按 `power_off` 能力门、电池与充电按 `charge_enable` 能力门 |

**隐藏组**：唤醒（唤醒词未编译 + 无振动硬件，能力门控，代码保留）、通知（第二期）。**界面仅 CN/EN**（`muse_lang.c` 运行时切换）；**默认 24h+UTC+8**（`muse_clock.c`）。
**麦克风关闭 ≠ 静音**：麦克风关闭停止全部收音（含唤醒词与通话），按住说话给可理解提示、不录音不入队，状态栏图标常驻；静音只关输出。软件态（两板无硬件麦克风断电开关）。
**两个删除范围（两个独立函数，不可混）**：
| 操作 | 删除 | 保留 |
|---|---|---|
| 清除本地数据（隐私组） | 对话记录、回复字幕、待发留言 | 账号绑定、网络配置、设置 |
| 恢复出厂 = 解绑（系统组） | 账号绑定 + 网络配置 + 全部设置 + 全部本机记录 | 无（回到出厂状态） |

## 7. 状态显示

### 7.1 电量（FR-14 / FR-07）
- **读数来源**：216 = AXP2101（`muse_pmu_read_power`，填 `muse_power_t`：百分比/mV/charging/usb/charge_done）；AIDOL = CW2015（`aidol_power_read`，电压/SOC；**无 VBUS/充电状态线** → 充电态显「未知」）。**CW2015 gauge_init 已实现**：唤醒 → 写 64 字节 BATINFO profile → quick-start（上电休眠未初始化是此前读零的根因）；宿主测试覆盖，**上机复验待做**；读失败仍有限频告警 + 中性空轮廓兜底。
- **显示**：图标 + 百分比数字 NN%（216 充电中闪电/已充满满格/未充电；AIDOL 充电态未知）。充满停充默认由电源硬件管理；216 充电保护（§7.4）暂停充电期间如实显「未充电」，不显示假充电中。
- **无效读数**：读取失败显中性灰空电池轮廓（无数字、无警告三角——三角留给真正告警），充电状态未知、时间未同步分别如实显示；不得显示为 0%/已充满/默认值；恢复后更新。
- **低电保护（FR-07，`muse_battery_policy.c`，纯逻辑宿主可测）**：≤15% 图标转低电（WARN15）、≤10% 一次「电量低」toast（WARN10，充电后重新武装）；迟滞 2% 防读数抖动。电压 ≤`shutdown_mv` 连续 5 次读数（2s/resting 10s 采样，约 10–50s）→ CRITICAL → 关机。**仅电池供电触发，USB 不触发**。`shutdown_mv` 先测电池再设（C-05）。
- **板级关机差异**：216 CRITICAL → `muse_pmu_power_off`（AXP2101 真关机）；AIDOL `power_off=sleep_board`→`aidol_power_off`：安全停服 + 深睡，低电走 `wait_for_charge`（深睡 + 120s 定时唤醒复检，**RTC 看门狗监督**），充电恢复（≥`AIDOL_POWER_WAKE_MV`）后继续；`aidol_power_preflight` 开机低电预检。**AIDOL 非真关机**（EC190707 硬件锁存，手动关机靠硬件电源键）。

### 7.2 时间（FR-14）
- **校时**：Wi-Fi 连通后 NTP（`esp_sntp`，`muse_clock.c`）；手机写入保留作回退。
- **保持**：216 = PCF85063 RTC（`boards/pcf85063.c`，共享 I2C 0x51，备份电源轨供电，重启不丢时间）；AIDOL 无 RTC = NTP + 软件计时（重启后需联网重校）。
- **默认 24 小时制 + UTC+8**（`CLOCK_DEFAULT_OFFSET_MIN 480`）；时区与 12/24 制设置可改、配网时初设；NVS `tz`/`hour12`。
- **无效态**：无有效时间显「时间未同步」，不得显默认日期；恢复后更新。

### 7.3 状态栏与待机时钟
- 状态栏亮屏常驻（§6.1），唤醒亮屏第一眼可见电量与时间。
- **待机时钟（第二期）**：灭屏前或低功耗态显静态时钟；216 AMOLED 黑底静态画面省电（HOLD 态刷一帧自保持），开关在设置显示组。AMOLED 常显防烧屏：像素周期微移 + 限时全灭（约 30 分钟）+ 低亮度（数值待标定）。AIDOL LCD 背光特性不同，功耗逐板测。

### 7.4 充电保护（FR-07，仅 216）

设计依据见 [design/charge-protection.md](design/charge-protection.md)（AXP2101 公开数据手册逐位查证）。

- **执行器**：`muse_pmu_charge_enable(bool)`——AXP2101 REG 0x18 bit1（主电池充电使能）**读-改-写，只动这一位**（bit3 电量计/bit2 纽扣电池/bit0 看门狗保持原值），写后读回校验，失败返回错误。**绝不写充电电流/电压/终止电流寄存器**；初始化只读回充电参数记日志、确认看门狗关。
- **状态机**：`muse_charge_limit.c`（纯 C，宿主可测 `test_muse_charge_limit.py`）。挂在输入任务现成电源读数路径（亮屏 2s / 显示暂停 10s），无新任务；仅 `charge_enable` 非 NULL 的板运行。
  - **停充**：USB 在 + 保护开 + 上限 <100，连续 3 次读数 ≥ 上限 → 清使能位停充保持。
  - **恢复**：连续 3 次读数 ≤ 上限−5% 且距上次切换 ≥120s → 置位恢复充电。
  - **充满兜底**：上限 <100 时芯片自报充满（`charge_done`）→ 立即停充——电量计低估或刚调低档时，防芯片自主回充把电池长期维持在满压。
  - **中途调档立即生效**：设置写入即通知输入任务重读重评估。调高且当前低于新上限 → 续充到新上限；调低且当前已高于新上限 → 立即停充保持，**不强制放电**（NVDC（Narrow Voltage DC，窄压直流电源路径）架构：USB 在时系统由 USB 供电、充电路径独立，电池静置仅自放电）；关保护/100% → 交回芯片自主充满。
  - **失效安全永远回正常充满**：读数失败或无百分比（-1，含无电池）保持最后命令态不翻转，连续 5 次 → 置位恢复充电并记日志；停充写入连续 5 次失败 → 同样回充满；PMU 系统复位使能位回默认 1（安全方向），固件每次启动在**首个有效读数后**按设置重新施加，不在电量未知时盲写。
  - **每次有效读数重申命令态**：硬件把使能位置回（PMU 复位/插适配器）在一个读数周期内纠正。拔 USB 清保持态，再插电重新评估。
- **设置**：系统组「电池与充电」子页（深度 3）：保护开关（默认开）+ 上限四选一 80/85/90（默认）/100%（充满，等同关保护）+ 说明文案；保持中显示「已充至上限，暂停充电」。NVS `chg_prot`（u8，默认 1）/`chg_limit`（u8，默认 90；非法存值回默认）。`muse_board_t.charge_enable == NULL`（AIDOL）整行隐藏。
- **AIDOL 为什么没有**：TP4057 独立线性充电芯片，无使能线接 P4，插电自主充满，软件无法停充 → 不提供此功能，行为零变化。
- **验证现状（诚实口径）**：状态机宿主测试 9/9、PMU 驱动宿主测试 10/10（含只动 bit1、写失败上报、初始化不写充电参数）；**无电池（pct=-1）走失败读数路径 → 失效安全回正常充电已上机确认**。带电池充电安全台架（到档真停/无过充/掉档恢复/24h 防乒乓/停充点 OCV（开路电压）核对/中途调档/拔插再确认）**延后**——216 当前无电池，未做不宣称通过。电量百分比为芯片 ROM 默认曲线估计值，停充点精度待电池到位核对。

## 8. 云端与后端契约

产品级要求见 PRD §8（权威）；本节细化设备侧实现与需云侧确认的契约。Muse 云端不为 gadget 文字回复合成语音。**本 fork 使用官方云后端，不自建后端**（服务端多尺寸头像副本契约见 `esp32/docs/aidol-power-avatar-followups.md` §2，仅自建时适用）。

### 8.1 TTS 服务契约（FR-01）
| 项 | 契约 |
|---|---|
| 输入/输出 | UTF-8 文字；流式 MP3（Edge TTS 24kHz 单声道 48kbps，唯一可用格式；会话重采样 16kHz），按句切分 |
| 接口 | 上游 `muse_tts_provider_t` start/read/state/cancel（§4.2）；可取消配合打断 |
| 鉴权 | Edge TTS 免费端点无用户密钥，WSS + DRM v2 时钟令牌（需准确时钟，NTP 联动 §7.2）；**键控服务商 API key 已实现**：NVS 存储（`muse_tts_key`），配网下发 `tts.key`/`tts.region` 或设置输入；Azure 编译门控默认关。使用条款需核查 |
| 首字节预算 | TTS TTFB 提议 ≤1.5s（TTFA <3s 总预算的一部分）；**超预算自动切备用尚未实现**（当前触发器为失败计数） |
| 出错切换 | 合成失败保留文字，提示语音不可用 + 重试（FR-09）；**连续 3 次失败自动切持久化备用服务商（已实现）**，继承主授权；手动选择清除自动切换 |
| 首次使用告知 | 第一次发送回复文字前明确告知；换服务商同样告知（告知门，NVS 记已告知集合，未确认零外发） |
| 备用授权 | 备用服务商跟随主服务商授权，不单独再要一次授权 |
| 音色 | 服务商注册表（≤4，Edge 内置默认 + Azure 编译门控）+ 按服务商编译期音色目录（id+友好名+语言区域）；设置列当前服务商目录、显示友好名，切服务商目录外音色重置为默认（FR-13） |

### 8.2 账号能力发现（FR-01 模式 A）
没有现成查询接口（`muse_voice_call_ready()` 只查初始化）。设备发起一次通话试探，云端按凭据 + app_id 接受或拒绝（**404 = 未开通**）。能力缓存 UNKNOWN/ALLOWED/REJECTED：AUTO 下 ALLOWED/UNKNOWN → A，REJECTED → B；UNKNOWN 在首次通话试探时解析，之后无逐次试探延迟。**网络超时不能记为未开通**。手动选择覆盖 AUTO；重选 AUTO 重新武装缓存的拒绝（账号可能已开通）。试探只在用户按预拨指示单击后发生（§5.4），不后台试拨。云端若日后提供查询接口可替代。

### 8.3 设备控制命令通道（第二期灭屏语音调音量）
云端需能下发音量/亮度调节命令，支撑「大声点」「小声点」灭屏路径（一次云端回合，需联网；设备无本地语音命令识别）。**Muse 云侧等价命令通道尚不存在，需云侧确认**；提议 `device.set_volume`/`device.set_brightness`，经现有会话鉴权下发。主路径 = 本地控制栏 + 边缘滑（无需云、离线可用）；云侧语音调节仅为 eyes-free 灭屏可选增强，云侧短期不支持则延后。

### 8.4 通知分类 + 晚到回复取回（FR-08，第二期）
- **事件分类**：云端区分「回复完成 / 需要用户输入 / 失败」，设备据此给不同提示。设备侧映射现有 `agent.status` presence + 聊天事件；`muse_notify.c` 分类消费。
- **晚到回复**：打盹期间设备不可达。云端缓存晚到回复，设备醒后重连取回。**缓存时长提议 24h（需云侧确认）**；交付语义 = 至少一次 + 设备按 message_id 去重（不丢不重）。取回进通知列表。
- **主动通知**：设备唤醒前尽力而为；非当前对话通知默认关闭（FR-13）。
- **可达性取舍**：保持常连耗电 vs 打盹省电需量化后定；打盹叠加态「显示在线但实际不可达」须在 UI 如实呈现。

### 8.5 离线留言 RAM 补发（FR-12）
`CONFIG_MUSE_RESEND_NOTES=y`：`muse_voice.c` 把未达 Muse 的语音留言留 PSRAM 队列，联网按退避补发；`muse_resend.c` 是纯规则（宿主可测 `test_muse_resend.py`）。**仅 RAM，重启即丢**（跨重启持久化、保留时限、待发消息查看/撤销 UI 已移除，`MUSE_OFFLINE_QUEUE=n`）。
- **入队确认**：只有成功入队才提示「待发，联网后自动发送」；无法保存明确提示「未保存」+ 引导联网后重试。
- **补发可感知**：网络恢复补发，发送结果给反馈，不静默丢失。
- **诚实补发（无幂等键）**：`POST /chat/stream` 无幂等键，留言只在 Muse 不可能已收到时重发——body 从未结束，或 Muse 回了非拒绝错误。**完整上传但未获确认的留言可能已在聊天里，不重发两次**，提示「可能已发送：请在 Muse App 核对」。任何 4xx（除 408/429）= 拒绝。云端提供幂等键后才可安全自动重试（云侧待确认）。

### 8.6 数据路径告知 / 删除
| 数据路径 | 告知 / 删除 |
|---|---|
| 回复文字 → 第三方 TTS | 首次使用告知 + 换服务商告知（§8.1）；服务商侧留存依其条款 |
| 语音上行 → Muse 云端 | dictation 转写；云端语音留存/自动删除/人工复核退出契约依赖 Muse 云端能力，**需云侧确认** |
| 本机记录 | 离线留言仅 RAM（重启即丢）；清除本地数据 vs 恢复出厂删除范围见 §6.3 |
| 环境录音 | 不持续保存或上传；唤醒词开启时本地检测不保存不上传 |

### 8.7 配网体验设计（FR-11 细化）
配网是一次必须成功的关键旅程：
- **D1 通路按板选可靠方式**：Muse 官方配网走 BLE（Muse Link setup over BLE GATT，手机 App 写 token+凭据、talk 键确认）。**216（S3 原生 BLE）与 AIDOL（P4+C6 hosted-BLE，C6 固件兼容已验证：host 2.12.13 ↔ slave 2.12.8 握手成功）均以官方 BLE 配网为主路**。
- **SoftAP+网页兜底：加固完成，编译宏保持关（决定）**。上游 #886 评审的六项问题在本 fork 逐一核实**已正确**（骑上游已合并的 #886）；补齐三项缺失断言的宿主回归覆盖（HTTP recv 时限 4s + 单次 500ms + `PORTAL_REQUEST_MAX` 上界、热点关闭恢复运行期 Wi-Fi 省电策略、灭屏中途加入不取消成功连接），`test_wifi_portal` 11/11 + `test_muse_wifi_keeper` 13/13，**test-only，无生产源码改动**。`CONFIG_MUSE_WIFI_PORTAL` 默认 n 且 Kconfig 门控 `MUSE_BOARD_WAVESHARE_S3_18`，**两产品板 overlay 均未设 → 未编译进任何产品镜像，当前 SoftAP RAM 成本 = 0**。**启用延后到 BLE 配网实机确认可靠**；届时需放宽板依赖、测两板内存增量、上机验证（上游 open PR #909 可参考）。启用后 portal 按需瞬态：~8–9KB PSRAM 会话 + Wi-Fi AP/DHCP 内部缓冲，仅 ≤3 分钟配网窗，零待机成本；不解决 Portal 认证（D2 可达性探测仍必需）。
- **D2 互联网可达性检测（禁止「拿到 IP 即成功」）**：配网成功判据 = Wi-Fi 连通 **且** 互联网可达（captive-portal 探测，`muse_recovery.c`）。检测到 Portal 拦截 → 明确提示「此网络需网页认证，设备无法完成；请换家用 Wi-Fi/手机热点，或将设备 MAC 免认证」并**显示设备 MAC**。失败分类：密码错 / 连上无互联网（Portal）/ 云端不可达 / 超时，分别提示。
- **D3 单手机热点顺序引导**：配网表单只存 SSID/密码，提交时不要求目标热点在线；设备提交后重试连接（窗口 ≥60s）；UI 引导「提交后再开手机热点」。超时回配网态可重试。
- **D4 不要系统蓝牙配对（若用 BLE）**：引导「在 App 内连接，勿在系统蓝牙配对」；设备 `sm_bonding=0`。
- **D5 二维码动态自洽**：动态含设备型号/MAC/配网会话，指向 Muse 自家 App；不静态 baked 图。
- **D6 状态屏幕全程可见 + 失败可恢复**：屏幕显示配网态（进度/失败原因）；失败分类提示 + 重试；不卡黑屏。
- **D7 凭据持久化 + 重启续配**：已存 Wi-Fi 凭据/配网进度 NVS 持久化，重启不丢、续配；恢复出厂才清除。
- **D8 配网与云激活分离**：Wi-Fi 配网（链路）与 Muse 云账号激活分步、分别提示。
- **D9 配网模式可切换（延后）**：BLE ↔ SoftAP 按键切换 + 超时兜底的设计保留，但 SoftAP 未编译进产品镜像（见 D1），**当前产品镜像不可切换**；随 SoftAP 启用评估一起落地。

## 9. 内存 / flash 预算

数字明细之家：[design/memory-budget.md](design/memory-budget.md)。本节写实现门与复核责任。构建效率实践见 [DEV_WORKFLOW.md](DEV_WORKFLOW.md)，本文不重复。

### 9.1 四道构建门禁 + 运行期 DMA 探针 + 构建工具
`tools/muse/board.sh` 构建后自动跑（两板）：
| 门 | 脚本 | 阈值 | 范围 |
|---|---|---|---|
| 内部 DIRAM | `check_memory_budget.py` | >60% WARN / >75% FAIL | esp32s3（`esp_idf_size` map） |
| 内部 SRAM | `check_ram_budget.py` | >60% WARN / >75% FAIL | S3/P4（IRAM+DRAM 静态 / 可用内部） |
| PSRAM | `check_ram_budget.py` | >70% WARN / >85% FAIL | S3/P4（`.ext_ram.bss` + XIP-from-PSRAM 拷贝，按 64KB MMU 取整） |
| flash 体积 | `check_flash_size.py` | ≥90% WARN / ≥98% FAIL / 超槽 HARD FAIL | 各板 app 槽（216 4MiB / AIDOL 8MiB），读分区 CSV `ota_0` |

阈值可经环境变量/参数覆盖；`MUSE_*_STRICT=1` 时 WARN 也退出非零。**静态门禁不能覆盖运行期碎片**（216 曾在静态 56.75% 健康值下崩溃）→ 必须配运行期探针：
- **`muse_audio_dma_probe()`**（`muse_audio.c`）在音频 init 里程碑查 `heap_caps_get_free_size`/`largest_free_block(MALLOC_CAP_DMA)`；largest < 16KiB（`NOISE_TX_DMA_RESERVE_BYTES`，TLS TX 储备）→ 一次性 `ESP_LOGW` 告警，**不 crash、不 abort**；每条新音频路径强制 `dma_fits()` 预检。未配网时 largest < 16384 的告警属预期。
- **运行态内部 RAM 最坏负载门**（T-13，上机）：第一期配置最坏负载（TTS 播放 + 头像 + AEC 插话 + Wi-Fi 连接瞬间并发）内部 8 位堆最低值与最大连续 DMA 块须满足申请；未过门 → 降级头像或禁用该 AEC 路径复测。配网后 lazy-BLE 释放再测。

**构建工具（门禁之外）**：
- **刷前 token 镜像校验（fail-closed）**：`tools/muse/sdk_token_guard.py image BUILD_DIR` 在 `board.sh flash` 前校验 `muse-gadget.bin` 内 token 与构建配置/树外碎片一致；未配置 token 则镜像不得含任何 `mgst_` token。不符拒刷。`fingerprint` 子命令只打长度+SHA-256 前缀（fail-open）。
- **本地尺寸趋势（fail-open，绝不挂构建）**：`tools/muse/size_trend.py record` 构建成功后追加 flash/内部 SRAM/PSRAM 进本地历史（gitignore），打印与上次同配置构建差值 + 双板表；抓四门禁绝对阈值漏掉的阈下蠕变与共享核心跨板副作用。

**PSRAM 开关（共同地基）**：`MUSE_STATIC_BUFFERS_IN_PSRAM=y`（静态 .bss 挪 PSRAM）+ `MUSE_STACKS_IN_PSRAM=y`（任务栈挪 PSRAM，TCB 留内部）+ `HOMEHUB_SETUP_TASKS_IN_PSRAM=y`（配网 helper 栈）。新增大缓冲一律 PSRAM，经 `linker.lf` 显式路由。**必须留内部**：I2S DMA、LVGL 带、ISR 栈、BLE blob、flash-write 基础设施、SDMMC DMA。
**AIDOL 红旗**：须保住 `MUSE_STATIC_BUFFERS_IN_PSRAM=y` + `SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`，否则 muse 静态缓冲（约 51K）回落内部 RAM。

### 9.2 flash 分区 / OTA
**216（16MiB，`partitions_muse.csv`）**：
| 分区 | 类型 | 大小 | 用途 |
|---|---|---|---|
| nvs | data/nvs | 48 KiB | 设置 + BLE 绑定 |
| otadata / phy_init | data | 8 / 4 KiB | OTA 状态 / PHY |
| ota_0 / ota_1 | app | 各 4 MiB | 双 OTA 槽 + 回滚 |
| prod_data / prod_bak | data | 各 4 KiB | 产品参数 |
| apps | littlefs | 2 MiB | WASM 应用（本期不用） |
| files | littlefs | 4 MiB（@0xA30000） | 设备文件（216 头像 file-motion 包；已初始化） |
| mg_queue | data | 1856 KiB | BLE 音频离线队列（本期不用） |

**AIDOL（32MiB，`partitions_aidol_p4.csv`）**：双 OTA 槽各 **8 MiB**，files 4 MiB（尚未初始化，头像内嵌），apps 2 MiB，mg_queue 1856 KiB，其余同几何规则。
- **实测参考**（统一固件、esp_aec 直连 + file-motion 基线时点）：216 release bin ≈3,543,040 B = 4MiB 槽 84.47%，DIRAM 48.98%；AIDOL release bin ≈4,001,792 B = 8MiB 槽 47.71%，DIRAM 28.53%。**后续特性合入后的精确值以 board.sh 门禁输出为准**（本文不宣称最新实测）。
- **字体是 216 第一大 flash 项**（Noto CJK16 + zh_28/20 + montserrat）；CJK 子集化（3500 常用字 + UI 并集）已做，进一步子集化属机主决策（生僻字字幕风险）。
- **保留双槽 + 回滚**（`ROLLBACK_ENABLE=y`）；gadget 构建拒官方 Wi-Fi OTA 覆盖定制（`MUSE_GADGET_WIFI_OTA_SAME_BOARD=n`）；**发布前换私有签名密钥**（现用入库公开 dev 密钥，`SECURE_SIGNED_APPS=y`/`SECURE_BOOT=n`）。机制详见 [design/ota.md](design/ota.md)。
- FR-10：低电暂缓更新 + 提示；失败可理解提示 + 重试入口；新固件启动失败自动回滚 + 告知（`muse_recovery.c` + `main/ota.c`）。
- **AIDOL 32MiB**：OTA 不重写分区表，改表须 USB 重刷。**32MiB PSRAM 不解决 app 槽溢出**（槽上限与 PSRAM 无关）。

### 9.3 PSRAM 总量复核
216 PSRAM 共 8MiB；AIDOL 主机 32MiB。新增大缓冲一律 PSRAM，须核总量不溢出。
- **216 XIP-from-PSRAM 实占约 3.875 MiB**（代码+rodata 启动拷入 PSRAM，实测）。8MiB − XIP − ext-bss 约 70K − 缓冲 → 空闲约 1.44 MiB（配网前 boot 吻合）。
- 聊天/TTS 流缓冲（MP3_BUF 512KiB + IN/OUT）、头像短片（准入门槛 1.75MiB，非固定实占）、Wi-Fi/lwIP、AEC 板侧缓冲均计 PSRAM。
- **收敛杠杆**：file-motion 头像出 app 槽（216 已做）；CJK 子集化；离线仅 RAM（无落盘配额）；头像包分辨率/时长。复核责任：T-13 上机测 XIP 后 PSRAM 空闲 heap 与最坏并发。
- AIDOL 32MiB PSRAM 同配置余量宽裕，但 app 槽溢出须单独核（§9.2）；P4 显示/音频峰值与 C6 并发联网/配网空闲堆/丢包须单独台架实测（C6 余量不能由主机推算）。

### 9.4 lazy-AEC + lazy-BLE（216 内存杠杆）
- **lazy-AEC**：配网期推迟音频/AEC 初始化，把约 28KiB 内部 DMA 留给头像解码（§3.2）；配网后首次语音读写时重试。
- **lazy-BLE**：216 配网后释放 BLE 控制器，回收约 41K 内部 DMA（另有 16.6K IRAM 需编译期裁剪才省）；helper 栈入 PSRAM 再腾约 8K。**铁律**：`esp_bt_mem_release` 后绝不原地 re-init（连续块已碎片化），重配网走 reboot 或软停。BLE 仅用于配网；恢复/重配网靠 SAFE + 设置入口（§5.5）。

## 10. 分期实现任务

分期范围以 PRD §9 为唯一权威；下表把分期拆成可执行任务，每项标范围/依赖/验收（T-xx 见 §11）。**P1 主体已合入产品分支**；剩余验收与收尾见 §12。

### 10.1 第一期（P1，T1–T19）
| 任务 | 范围 | 依赖 | 验收 |
|---|---|---|---|
| P1-T1 Edge TTS 流式 | WSS+DRM v2（CS64-SHA256）+ 真流式 MP3；24kHz 单声道；S3 provider | 无 | T-01 |
| P1-T2 上游同步 + fork | 锁定上游 base（#828/#751/#792 已含）；尺寸基线；双板构建绿 | 无 | provider/`echo_cancelled` 钩子在位 |
| P1-T3 TTS 双模式 + 策略 + 模式 A | 按句首句优先；首次告知门；AUTO 试探 404 回退 + 手动覆盖；**键控鉴权 + 3 次失败自动切备用 + Azure 编译门控（默认关）**；模式 A 接入（预拨指示、idle/时长 UX、issue 508 下行验证） | T1,T2 | T-01/T-02/T-16/T-25；FR-01（A/B） |
| P1-T4 按键角色 + 语义派发 | 双击窗；216 PWR 退出说话、BOOT 短按/双击/长按；AIDOL 单键复用 | T2 | T-05；FR-05/06 |
| P1-T5 反馈契约引擎 | earcon；Silent/DND；能力兜底梯；未读标记；关机反馈中文 | T2 | T-08/T-09；FR-04（亮屏） |
| P1-T6 起始提示音门控 | 开麦前播完上升短音；浅睡唤醒→提示→开麦 | T4,T5 | T-01 延迟；FR-02 |
| P1-T7 字幕持久 | 字幕不自动消失；全文保留 + 溢出报告 | T3,T4 | T-06；FR-03 |
| P1-T8 显示状态机 + 头像（亮屏） | 深度三级 × 显示电源态；AMOLED 防烧屏；talk 与亮屏解耦；默认土豆 5 状态 + 账号 opt-in 互斥 + file-motion（216）+ 静帧兜底 | T4 | T-04/T-23；FR-05/头像 |
| P1-T9 控制 UI + 边界调节 | 状态栏/下滑控制栏/边缘调音量；音量亮度边界 + 延迟 NVS | T8 | T-07；FR-15/16 |
| P1-T10 设置五分组 | NVS；删除范围两函数；CN/EN；护眼暖色；圆屏适配；TTS key/备用行 | T9 | T-10；FR-13 |
| P1-T11 状态显示 + 低电保护 | NTP（默认 24h+UTC+8）+ RTC；电量/充电态/未知态；状态栏；低电两档 + 危急关机 + 充电恢复（216 真关机/AIDOL 深睡定时复检 + RTC 看门狗） | T9 | T-07/T-22；FR-14/07 |
| P1-T12 离线 RAM 补发 + 错误恢复 | 入队/补发/诚实语义；FR-09/10/11 提示 + 恢复；降级模式 LVGL 锁 | T3 | T-11/T-12；FR-09/10/11/12 |
| P1-T13 内存开关 + 门禁 + 最坏负载 | PSRAM 开关；四道构建门禁；运行期 DMA 探针；token 镜像校验 + 尺寸趋势；最坏负载上机 | T3,T8 | T-13；PRD §7 |
| P1-T14 AIDOL 板级 bring-up | 板文件 + CW2015（含 gauge_init）/I2C + 单键 + JD9855/CST816S + C6 hosted + 马达 GPIO46；钩子按契约填；BLE 配网上机 | T2 | T-01…T-13 在 AIDOL 复跑；FR-05/06/14 |
| P1-T15 MIC3 路由 + 增益标定 | ES7210 TDM + 独立 esp_aec + `echo_cancelled`；216 从头标定（§11.3）；预算复核 | T2,T3 | T-14；FR-04 插话 |
| P1-T16 AEC 标定工具 + 验证 | `muse_aec_cal.c`/`>aec_cal`；4 步验证；半双工回退 | T2,T3 | T-15；AEC |
| P1-T17 AIDOL AEC + 标定验证 | 共用前端 + 27dB 起点复测 + 增益切换 | T14 | T-14；FR-04 插话 |
| P1-T18 插话参数标定 + duplex 门 | 切断 <200ms、起播宽限 300–500ms、误打断续播、附和词过滤（待标定；云侧待确认） | T15/T16/T17 | T-14；FR-04 插话 |
| P1-T19 充电保护（216） | PMU 使能 API + 状态机 + 钩子 + glue + 「电池与充电」子页（§7.4） | T9,T11 | T-24；FR-07（带电池台架延后） |

### 10.2 第二期（P2）
灭屏旅程在第一期基座稳定后启动（增量交付）；第一期已保留灭屏 seam，不返工。
| 任务 | 范围 | 依赖 | 验收 |
|---|---|---|---|
| P2-T6 灭屏旅程 | quiet-turn + 闪帧 + 低功耗唤醒 + Wi-Fi 打盹可靠性；独立体验设计 | P1 稳定 | T-17；FR-04/05（灭屏） |
| P2-T7 通知 + 晚到取回 + 未读 | `muse_notify.c`；云端缓存取回（§8.4）；未读指示；通知列表 | T6 | T-18；FR-08 |
| P2-T8a 连续对话（FR-17） | duplex 门控 + 进入/退出；超时标定；依赖模式 A + AEC | 模式 A；P1 AEC | T-19；FR-17 |
| P2-T8b 回复后收听窗（FR-18） | 窗子态 + opt-in；窗长/超时标定；模式 B 即可、无需 AEC | P1 模式 B | T-20；FR-18 |
| P2-T9 抬腕唤醒（216 IMU） | QMI8658 板钩子 + 解除 Kconfig 板锁 + 唤醒功耗预算 | P1 | T-21；FR-06 |
| P2-T10 待机时钟 + 灭屏音量 + 低电语音 | 待机时钟 HOLD 帧 + 防烧屏；216 灭屏音量组合 / AIDOL 语音命令；低电交互间隙语音播报 | T6 | T-22；FR-14/15/07 增强 |

## 11. 验收测试设计

验收口径之家 = PRD §10；本节映射成测试用例与标定程序。数值目标是设计目标，上机标定后收紧或预登记，不在本 SPEC 硬编码为验收门。

### 11.1 测试用例（映射 PRD §10）
| ID | 验收项 | 程序 / 通过判据 | 期 |
|---|---|---|---|
| T-01 | 新手端到端 + 醒着态延迟 | 成人新手实测；按下→准备反馈 <0.1s（≠开麦，五时点分记）、松手→思考 <0.3s、松手→首音频 <3s（TTFA 与思考反馈分测）；长回复按句连播不截断；弱网首播不卡顿；首句播放中取消即时 | 一 |
| T-02 | 感知响应 | 新手等待回复不认为卡死、不重复提问 | 一 |
| T-03 | 语音自然度 | ≥3 名听者 1–5 打分，均分 ≥3.5 | 一 |
| T-04 | 状态可辨认 + 圆屏不裁切 | 新手能说出在听/在想/在答；静音下凭图标/文字辨认；AIDOL 圆屏边缘不裁切 | 一 |
| T-05 | 按键语义按状态表 | PRD §5.4 表逐项抽查（待定义格除外） | 一 |
| T-06 | 字幕持久 | 字幕不自动消失；全文保留 + 溢出报告；无音频不播旧回复 | 一 |
| T-07 | 电量/时间/控制栏/边界 | 校时后与手机一致、默认 24h+UTC+8；216 备份供电重启不丢时间；断网冷启动/电量失败显未知；电量图标+NN%、Wi-Fi 离线斜杠可辨、圆屏顶行不溢出；调亮度音量即时；默认亮度按板；216 防烧屏生效；音量 0=静音转文字（不发 TTS 请求）、亮度最低仍可读；重启保留；提示音 0 回复仍可听；边缘上下滑与向内滑不误触；护眼暖色即时+重启保留 | 一 |
| T-08 | 每状态可感知 | 亮屏/静音/勿扰/自动灭屏后按键唤醒各抽查 ≥1 通道；正常灭屏与静音+无马达闪帧兜底分测 | 一（灭屏二） |
| T-09 | 静音意图被尊重 | 静音回复转文字；勿扰不抑制用户发起回合 | 一 |
| T-10 | 设置可达 + 返回 | 控制栏图标 / 216 长按 BOOT 可达；任何页面短按主键回待机；CN/EN 切换；圆屏排版 | 一 |
| T-11 | 失败路径 | 关麦后按住不录音不入队、唤醒词不响应；合成失败可读文字；配网失败可恢复；离线有提示；更新失败可回滚；面板故障有提示+恢复；换服务商重新告知、首次告知前零外发 | 一 |
| T-12 | 离线 RAM 补发 + 删除范围 | 已入队留言联网补发、诚实「可能已发送」不盲重发；重启即丢（RAM）；清除本地数据后绑定/网络仍在；恢复出厂后回到出厂态 | 一 |
| T-13 | 内存门禁 + 最坏负载 | 四道构建门禁 PASS；集成后最坏负载（满队列→重连补发→播放+头像+AEC 插话→设置保存 + 回复播放/录音交替，Wi-Fi 重连并发）内部堆最低值/最大 DMA 块/PSRAM/栈水位达标；不崩溃；未过门降级复测 | 一（含 AEC；二期 FR-17 重跑） |
| T-14 | 语音插话 | MIC3 硬件回采路径逐板验证；插话成功率达标；不自打断；起播后 300/500/1000ms 分测，区分宽限屏蔽与有效打断（切断 <200ms）；AEC 未就绪回退半双工、按键打断正常 | 一 |
| T-15 | AEC 标定 + 4 步验证 | 216 增益/延迟标定后 4 步验证通过；预算复核过门；半双工回退 | 一 |
| T-16 | 模式 A 通话 | 预拨指示单击拨出、双击首击不误拨；通话中再按挂断、按住留言；AUTO 试探 404 回退 B 并缓存、手动覆盖；issue 508 下行非全零；AEC 就绪全双工 | 一 |
| T-17 | 灭屏旅程 + 唤醒延迟 | 新手可完成灭屏对话；浅睡唤醒 <1s、打盹重连以秒计；屏始终不亮（闪帧兜底不算强制亮屏） | 二 |
| T-18 | 通知 + 晚到取回 | 打盹重连取回缓存期内晚到回复不重复提示；多条晚到进列表；静音+振动关错过通知亮屏有未读可回看；关闭非当前对话通知后不提示 | 二 |
| T-19 | 连续对话（FR-17） | 进入后多回合免按键、不自打断；按键/超时/静音退出可靠；无可用 AEC 不提供 | 二 |
| T-20 | 收听窗（FR-18） | 开启后回复结束免按键追问、开窗有可见/可听指示、超时自动关；默认关时回复后不开麦；模式 B 无 AEC 单独验收 | 二 |
| T-21 | 抬腕唤醒（216） | IMU 抬腕唤醒可用；AIDOL 无此项 | 二 |
| T-22 | 低电 + 待机时钟 + 灭屏音量 | 低电两档尊重勿扰；危急按板验证（216 真关机；AIDOL 安全停服+深睡+充电恢复+剩余电流实测）；待机时钟静态显示；灭屏调音量可用 | 一（低电）/二（待机时钟/灭屏音量） |
| T-23 | 头像 | 默认土豆 5 状态随回合切换；账号 opt-in 同步成功切换、与默认互斥；文件缺失回退静帧；216 file-motion 读 /files | 一 |
| T-24 | 充电保护（216） | 宿主：状态机 9 用例 + PMU 10 用例全过（已跑）；上机：无电池失效安全回正常充电（已确认）；**带电池台架延后到电池到位**（到档真停/无过充/掉档恢复/24h 防乒乓/停充点 OCV 核对/中途调档/拔插再确认/失效安全/读数未知/AIDOL 回归，§7.4）；AIDOL 设置行隐藏 + 充电行为零变化 | 一（台架延后） |
| T-25 | TTS 键控鉴权 + 自动切备用 | 宿主：策略/键控测试全过（已跑）；上机：真实 key 配网下发/设置输入、连续 3 次失败自动切持久化备用、手动选择清除自动切换、备用继承主授权——**待真实账号上机验证** | 一（上机待验） |

### 11.2 标定项（上机/台架，数值待标定）
| ID | 标定项 | 方法 | 落点 |
|---|---|---|---|
| C-01 | TTFA 分级预算 | 松手→首音频分段测：dictation 终稿 / chat 首句 / TTS TTFB / 解码预缓冲；TTFB ≤1.5s 纳入 <3s 总目标 | §4.2/§8.1 |
| C-02 | 思考反馈延迟 | 松手→思考态提示 <0.3s | §5.3 |
| C-03 | 浅睡/打盹唤醒延迟 | 按键唤醒到可用，浅睡 <1s；打盹重连以秒计 | §5.1 |
| C-04 | 插话成功率 + 参数 | 切断 <200ms、起播宽限 300–500ms、误打断续播、附和词过滤 | §4.4 |
| C-05 | 电池关机阈值 + 断电能力 | 先测电池放电曲线再设 `shutdown_mv`（两板）；AIDOL 深睡剩余电流与充电恢复复检 | §7.1 |
| C-06 | AEC 增益 + 延迟 | 216 MIC3 回采增益扫 + 延迟（从头标）；AIDOL 27dB 起点复测 | §4.3/§11.3 |
| C-07 | 最小可听音量 | 最低非零档清晰可闻阈值 | §6.2 |
| C-08 | 最大不失真音量 | 扬声器/功放不失真上限，防削顶 | §6.2 |
| C-09 | 亮度最低可读档 | 约 5–10% 仍可读，不全黑 | §6.2 |
| C-10 | 连续对话退出超时 / 收听窗长 | 提议 30s / 5s 起步，实测调整 | §4.5 |
| C-11 | 续航阈值 | 上机标定后预登记（设计目标非验收门） | PRD §7 |
| C-12 | 充电停充点核对（216） | 电池到位后各档停充静置测 OCV，对照显示 % 与电压（电量计为 ROM 默认曲线估计值）；偏差过大先修电量计认知再放行 | §7.4 |

### 11.3 台架程序（AEC 标定）
216 基本不需额外硬件：板子 + 测试固件 + 主机计算；示波器/逻辑分析仪可选。本地测试台 `MUSE_LOCAL_TEST`（`>aec_cal`）已在设备跑通。
- **MIC3 路由 + 增益扫**：ES7210 切 TDM 选 MIC3 → 取主麦槽 + 回采槽 → 播 1kHz 测试音扫增益看哪个槽动（确认槽序）→ 设回采增益峰值不削顶（AIDOL 27dB 起点，目标峰值约 9600–30000）→ 主麦待机 30dB/对话 9dB 切换、每次 open 重设（ES7210 每次 open 归零增益）→ 接 `echo_cancelled` 验证。
- **4 步验证**：长回复用户静默不自听；同一通话两次插话都送达且之后仍能播完整回复；静音/重连/长 idle/电量/不同音量；记录通话中 free internal heap + largest block，确认不掉话、无 watchdog/panic。
- **AIDOL 回采验证**：27dB/30↔9dB/槽序起点接进源码，实物复测（起点为初始值，未在实物复测）。
- 辅助：安静环境 + 已知测试音源；公开开源声学检查工具可分析麦采集。

## 12. 风险与待标定

### 12.1 继承 PRD 风险
PRD §12 是风险权威来源，本节列实现侧承接：运行态内存/延迟/续航上机标定（§9/§11）；浅睡首词丢失门控（§4.1）；Edge TTS 免费端点 DRM 演进 + 设备侧全链路联网验证；AEC 逐板标定（216 从头、AIDOL 27dB 起点复测）+ 半双工回退；Wi-Fi 打盹不可达与续航取舍量化（§8.4）；模式 A 下行 issue 508 联网验收前验证。

### 12.2 云侧确认项（仍开放）
- 云端语音留存/自动删除/人工复核退出契约（§8.6）。
- 设备控制命令通道 `device.set_volume/set_brightness`（§8.3，灭屏语音调音量）。
- 晚到回复缓存时长（提议 24h）+ 交付语义（至少一次 + message_id 去重）（§8.4）。
- 误打断自动续播、附和词过滤（§4.4，依赖云端能力）。
- 离线补发幂等键（§8.5，云端提供后才可安全自动重试）。
- Muse 旁聊路由（设备会话默认进独立旁聊，不污染主 chat；需云侧按 device 标签或独立 thread 路由）。

### 12.3 待标定 / 收尾项（已实现项不再列「未实现」）
- **待标定数值**：TTFA/思考反馈/唤醒延迟、插话参数、电池阈值、AEC 增益/延迟、最小可听/最大不失真音量、亮度最低可读档、连续对话超时/收听窗长、防烧屏数值、续航阈值、PSRAM 容量收敛。
- **剩余待办（收尾）**：
  - **联网验收**（需机主手机配网 + Muse SDK token）：真实云端通话、模式 A 404 回退、全双工打断、AEC 标定、SAFE/换绑、TLS 16K DMA 配网后实测、**TTS 真实 key/自动切备用上机（T-25）**。
  - **AIDOL 实机交互验证**：屏幕目视/触摸/录放/BLE 配网 + MIC3 AEC 标定 + **CW2015 gauge_init 上机复验**（初始化修复已落，读零是否消除待复验）+ 低电实机；codec 采样率（先试 16kHz 直跑）；可选给 C6 刷 2.12.13 使主从一致（当前 2.12.8 握手已成功，非必须）。
  - **216 充电安全台架**（电池到位后）：FR-07 带电池全项（§7.4）；当前 216 无电池，仅宿主测试 + 无电池失效安全已确认，不得宣称台架通过。
  - **SoftAP 兜底启用评估**：BLE 配网确认可靠后按需（§8.7 D1）。
  - **TTFB 超预算自动切备用**：当前触发器为失败计数；时延触发待做。
- **已落地（从旧「未实现/延后」清单移出）**：TTS 键控 NVS 鉴权 + 3 次失败自动切备用 + Azure 编译门控（默认关）；TTS 管线加固（扬声器关纯文字/背压/看门狗/全文保留）；降级模式 LVGL 跨任务锁 + AIDOL 深睡 RTC 看门狗 + 关机反馈中文；AIDOL 马达 buzz（GPIO46）；CW2015 gauge_init；SoftAP 加固（test-only，宏关）；token 镜像校验 + 尺寸趋势；提交历史线性化（线性-only 策略已生效）。
- **后续整理项**（不阻塞）：旧设置 UI 退役（先迁 Wi-Fi 子页）；AEC 模块去 216 命名（`s3_216_afe` → 共享名）；AIDOL files 分区初始化 + FILE_MOTION（216 配方可复用）。