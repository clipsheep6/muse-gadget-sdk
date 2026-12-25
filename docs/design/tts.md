# TTS 双模式设计

需求权威：[../PRD.md](../PRD.md) FR-01/FR-13；实现细节：[../SPEC.md](../SPEC.md) §4.2/§8.1。两板完全共享，无板级分支。

## 双模式（默认按账号能力自动选，设置可手动固定）
- **Mode B 可打断回合（核心）**：设备录音 → 云端原生 ASR → 回复文字 → 外部 TTS 流式 MP3 → minimp3 解码 + 重采样 16kHz → 扬声器。TTS 不可用回落字幕。
- **Mode A 原生实时通话（账号门控，一期可选）**：`CONFIG_MUSE_REALTIME_VOICE`，Wi-Fi `/voice/realtime`。手势：轻按发起（经双击判定窗防误拨）、通话中再按挂断、按住发语音留言。不采用 BLE 中继（那是手机 App 作客户端的路径，非独立终端）。
- **AUTO**：首次点按通话即试探，账号 404 → 缓存 REJECTED 无缝回落 B（后续直走 B，零额外每呼延迟）；成功 → ALLOWED；超时/5xx 不算能力裁决。手动覆盖：Auto / 强制 B（永不试探）/ 强制 A（仅 ALLOWED 可点）；重选 AUTO 重新武装缓存的拒绝。
- 连续对话（FR-17）是 Mode A + 板级 AEC 就绪之上的二期能力；回复后收听窗（FR-18）Mode B 即可、无需 AEC（见 [../SPEC.md](../SPEC.md) §4.5）。

## Provider 接入契约（上游 `muse_tts.h`，PR 828）

```c
typedef struct {
    bool (*start)(const char *text);
    size_t (*read)(uint8_t *buf, size_t len);
    muse_tts_state_t (*state)(void);
    void (*cancel)(void);
} muse_tts_provider_t;
```

状态：IDLE / RUNNING / DONE / FAILED。硬约束：
- `start` 必须拷贝文本（不存活于调用后）、**不得阻塞**（会话任务调用，取数放自己的任务经缓冲交字节）；返回 false = 本条转静默字幕。
- `read` 非阻塞拷出已到达 MP3 字节，0 = 暂无；DONE/FAILED 后 read 0 即结束。
- `cancel` 幂等；**单请求契约**：同一时刻只有一个请求活跃，被作废请求的剩余字节绝不能再从 read 返回（Edge 用世代号实现，新 provider 必须等价）。
- 注册经 `muse_tts_set_provider()`，四函数缺一拒收；**产品侧不直接调它**——策略层把自己的包装 provider 注册进去。

**会话侧接缝（新 provider 无需改动）**：按句喂文本（句末标点/换行切句，短句合并 ≥8 字符，首句立即 start，后续流水线）；provider 每次只收一个句子。Edge 已实现连接复用（见下），逐句不再重复握手与连接分配；新 provider 若每句新建连接，每请求固定开销会被逐句放大。失败回落静默字幕；打断经 `tts_cancel()`。

## 策略层（`muse_tts_policy.c`）
- **服务商注册表**（≤4，Edge 内置默认）：每家注册 name/显示名/ops/音色 setter/编译期音色目录（`muse_tts_voice_t`：id+友好名+语言区域）。设置页列**当前服务商**目录、显示友好名；切服务商时目录外已存音色重置为默认。
- **首次使用告知门**：未确认前任何回复文字零外发；告知按服务商名记、文案用服务商显示名；换服务商重新武装。
- **键控鉴权（已实现，`muse_tts_key.c`）**：NVS 命名空间 `muse_tts_key`；key/region 经配网命令下发（`tts.key`/`tts.region`）或设置页输入/清除；解析不改值缓冲；无日志泄漏。
- **自动切备用（已实现，设置开关门控）**：连续 `MUSE_TTS_FALLBACK_FAILS`（=3）次合成失败（start 被拒或 FAILED）→ 切到**已持久化的备用服务商**，继承主授权；成功合成清零计数。设置页「Auto backup」开关（NVS `autofb`，**默认开**）：关闭时主服务商失败只回落字幕，绝不切第三方。自动切换是 **RAM 内暂态**：用户手选的主服务商仍持久化在 NVS，重启即恢复；手动选择服务商清除自动切换并取消旧 provider 在途回复。设置页有 key/备用行。**TTFB 超预算触发尚未实现**（当前为失败计数触发）。
- **并发安全（已实现）**：策略层一把互斥锁串行化设置写入（模式/音色/服务商/授权）与会话侧 start/read/state/cancel；切服务商在同一锁内原子取消被替换 provider 的在途回复。
- **备用授权继承仍是文档化设计**：备用跟随主授权、不单独再要一次授权（SPEC §8.1，待 owner 评审）；「Auto backup」开关就是用户对这条自动路径的 opt-in 控制。
- 编译门 `CONFIG_MUSE_TTS_POLICY`（由 provider `select`），与 Edge 解耦。偏好持久化 NVS `muse_tts`（mode/prov/voice/cap_a/autofb/fbprov/nt_*）。

## 注册服务商
- **Edge TTS（默认，免费非官方端点）**：WSS + DRM v2 时钟令牌 `Sec-MS-GEC` = `CS64(16hex)-SHA256(64hex)`（改造版 SHA-256，`muse_tts_drm.c`，host 对照一致）；时钟容差 ±5 分钟 → NTP 校时必需；403 回拨时钟重试一次后回落字幕。**仅输出 24kHz 单声道 MP3**（`audio-24khz-48kbitrate-mono-mp3`；16kHz 格式与 raw PCM 被服务端静默拒绝）→ 会话任意率→16kHz 重采样。真流式（首块 ~1.5s）。无 SLA，使用条款需核查，DRM 会再演进。
- **Edge 连接复用（已实现，池容量 1）**：一条 WSS 连接服务一条回复的全部句子——每句一个新 turn（新 `X-RequestId` + speech.config/ssml），只有干净的 turn.end 才保留连接；失败/对端关闭/被打断即销毁，下次 start 重连（空闲被服务端关闭同样走重连）。这消除了逐句 ~16.4KB 内部 DMA 分配 churn（2×4KB WS 缓冲 + 8KB 客户端任务栈）与逐句 TLS 握手。已对真实 Edge 服务验证单连接 3 个 turn；host 测试覆盖复用/空闲断开/失败重连。
- **Edge 握手凭据 NVS 可覆盖（已实现）**：微软轮换 TrustedClientToken / GEC 版本 / UA 时，403 不是时钟回拨能修的。NVS `muse_tts` 字符串键 `edge_token` / `edge_gec` / `edge_ua` 可覆盖编译默认值，**重启生效、无需重刷固件**；键未设或为空则保留编译默认。
- **Azure AI Speech（编译门控第二服务商，默认关）**：`CONFIG_MUSE_TTS_AZURE`（depends VOICE_SESSION && SPIRAM，select MUSE_TTS_POLICY），键控（key + region），官方流式端点。默认不编译进产品镜像；启用需真实 key 上机验证。

## 管线加固（已实现）
- **Provider 中立流式核（`muse_tts_stream.c`，上游 PR #326 概念采纳、不 merge）**：有界 PSRAM 环 + 单请求队列 + 世代取消 + 生产者背压看门狗由 Edge/Azure 及后续 provider 共享；背压策略显式：**生产者等空间、绝不丢字节**，取消/置失败/停滞看门狗三者之一释放阻塞的生产者。host 测试：核级线程测试 + 真实 24kHz MP3 fixture 经小环流式解码与整文件解码逐样本一致（`test_muse_tts_stream.py`）、Azure worker 线程测试（`test_muse_tts_azure.py`）。
- 扬声器关闭/静音：回复**纯文字，不发起 TTS 请求也不取 MP3**。
- speaking 时长上限对活跃播放豁免 + 停滞看门狗；回复全文保留、超长溢出有报告。
- Edge 接收环背压 + 进度看门狗防卡死；取消世代防陈旧字节。
- 超大 WS 消息（超过 4KB 重组上限 `FRAME_CAP`）**显式判本请求失败**并告警，不再静默跳过——跳过会留下永远补不齐的重组缺口（可听的音频空洞或卡死的 turn.end）。
- 按句流式边合成边播、先播第一句降首音频延迟；预缓冲首块防卡顿。

## 静音/降级
Silent（含回复音量 0）抑制 TTS 转文字（silent paced 按阅读节奏）+ 文字持久；DND 只抑制通知、不抑制用户发起回合的回复；兜底梯见 [feedback-contract.md](feedback-contract.md)。

## 云侧事实
Muse 云端不为 gadget 文字回复合成语音（「Muse doesn't speak gadget replies」）；Mode B 必须外接 TTS。Edge TTS 的 Linux/Python 先例不等于 ESP32 路径——WSS+DRM+流式已 host 验证，连接复用已对真实 Edge 服务验证（单连接 3 turn）；设备端全链路（云端回合 + 解码播放）仍属联网验收。