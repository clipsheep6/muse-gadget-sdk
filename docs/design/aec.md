# AEC 与语音插话设计

需求：[../PRD.md](../PRD.md) §5.4/FR-01；实现：[../SPEC.md](../SPEC.md) §4.3/§4.4/§11.3。代码：`boards/s3_216_afe.c`（两板共用，命名含 216 但 AIDOL 也选；去 216 命名属后续整理项）。

## 决定路径：MIC3 硬件回声参考 + 独立 esp_aec
- 两板音频前端拓扑等价：ES8311 放音 + ES7210 采音；**MIC3 = 扬声器功放前电回采**（216 经衰减网络接 ES7210 MIC3P/N；MIC4 悬空）。
- ES7210 切 TDM 四槽（槽序 MIC1/MIC3/MIC2/MIC4，待台架终确认）：槽0=主麦、槽1=回声参考；一个 I2S 口全双工（TX 标准立体声 → ES8311，RX TDM ← ES7210）。路由参考公开 MIT 开源实现（78/xiaozhi-esp32 BoxAudioCodec，归属 `esp32/devices/licenses/xiaozhi-esp32.txt`）。
- **独立 `esp_aec` 直连**（`aec_create_from_config`/`aec_process`，`AEC_MODE_FD_LOW_COST`，`filter_length=4`，mic/ref/out 各 1 路，16kHz）。参考是**同步硬件回采**，不是数字播放参考 → 无需播放延迟队列。
- **弃完整 esp-sr AFE**：AFE 路径把 esp-dl/dl_lib 模型与卷积代码（~2.25MiB）整体拉进固件，功能开关裁剪不掉依赖链，216 的 4MiB 槽装不下。release 门 `tests/test_mic3_release.py` 三层断言（配置开前端 + 源码含 `aec_process` + map 无 esp-dl/wakenet/`afe_config_init`）。
- DMA 6×128（约 10KiB 内部），AEC 缓冲在 PSRAM；ES7210 每次 open 归零增益 → 每次重设。

## 打断能力分级（与交互深度 L0–L2 是两套分级）
| 级 | 能力 | 路径 | 状态 |
|---|---|---|---|
| L0 保底 | 按键打断（零 DSP） | 单击主键取消回合 + 冲刷播放 | 两板已实现 |
| L1 目标 | 硬件回采 AEC 语音插话（全双工） | MIC3 TDM + esp_aec → 置 `echo_cancelled` | 前端已接，增益待标定 |
| L2 退路 | 软件 AEC（数字播放参考） | 216 localtest 已跑通方法（lag ~21.8ms） | 未定标，可选 |

## `echo_cancelled` 架构缝（上游 PR 792，共享核不改）
1. 板级 `mic_read` 返回消回声单声道；AEC 就绪并验证后 `echo_cancelled()` 返回 true。
2. 共享语音循环自动判全双工：`duplex = !ptt && echo_cancelled && echo_cancelled()`。
3. 插话经 `muse_voice_call_barge_in()`：取消在途回复 + 冲刷播放（有握手）。
4. 收敛门：起播首段消回声未收敛可能漏回声 → 收敛窗后才开麦；上行衰减门 `muse_voice_set_duplex_gate()`（默认关）可选。
5. 插话参数（待标定）：有效打断切断 <200ms；起播宽限 300–500ms 防尾音误触；误打断自动续播、附和词过滤依赖云端能力（云侧待确认）。

## 半双工回退
AEC 初始化失败（DMA 不足等）→ 板回退双麦半双工路径（216 BSP 双麦；AIDOL 自建标准立体声，`mic_slot=0`）+ 按键打断，不崩溃。`CONFIG_MUSE_216_AEC_FRONTEND=y` 两板 release 同开（防 release/localtest 配置分叉）。

## 标定程序（台架，`MUSE_LOCAL_TEST` `>aec_cal` 已跑通）
1. **路由确认**：播 1kHz 测试音扫增益看哪个 TDM 槽动，确认槽序。
2. **增益扫**：回采增益峰值不削顶（AIDOL 27dB 起点，目标峰值约 9600–30000）；主麦待机 30dB/对话 9dB 切换、每次 open 重设。216 从头标。
3. **4 步验证**：长回复用户静默不自听；同一通话两次插话都送达且之后仍能播完整回复；静音/重连/长 idle/电量/不同音量；记录通话中 free internal heap + largest block，确认不掉话、无 watchdog/panic。
4. **预算复核**：过四门禁 + 运行期 DMA 探针。
辅助：安静环境 + 已知测试音源；公开开源声学检查工具可分析麦采集。

## 现状与开放项
216 localtest 台架方法已跑通（L1 硬件参考 lag 1.8ms/−47.4dBFS；ERLE 11.8dB 待标定）；AIDOL 上机 `MIC3 AEC ready` + 麦自检 −29.8dBFS。**两板增益都未定标**；真实通话全双工插话需配网后验收。标定未完成前不得宣称「已定标」。提议后续（**未实现**）：L2 标定激励改用宽带/chirp 信号（当前台架用 1kHz 测试音）。