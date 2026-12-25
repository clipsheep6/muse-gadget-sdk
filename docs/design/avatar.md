# 头像播放与存储设计

需求：[../PRD.md](../PRD.md) §5.3；实现：[../SPEC.md](../SPEC.md) §4.7。上游机制文档：[`esp32/docs/avatar-rendering.md`](../../esp32/docs/avatar-rendering.md)、[`avatar-sources.md`](../../esp32/docs/avatar-sources.md)。代码：`muse_avatar_motion.c` / `muse_avatar_pack.c` / `muse_avatar_render.c` / `main/avatar_sync.c`。

## 默认头像：毛绒土豆内置动效
- MAVPK01 包（`esp32/avatar/potato_pack.dat`，192×192、12fps、RGB565、纯黑底），tinyh264 软解（H.264 Constrained Baseline），两板同一管线。
- **5 个状态短片**：IDLE 待机/配网、WAKING 唤醒、WORKING 工作、MAKING 制作、WAITING 等待（dance/celebrate 已移除）。状态驱动：UI 每 tick 把回合态映射到 wanted clip；收听态复用 IDLE（眨眼/轻摆）。
- 生成器 `tools/gen_avatar_pack.py`（ffmpeg/libx264）；回归 `tests/test_avatar_potato_pack.py`。
- **静帧兜底**：`potato_still` 192px 无条件保留——文件缺失/损坏仍有头像。

## 账号头像 opt-in（默认土豆）
- 设置开启「同步账号头像」后才同步（静态 WEBP，`main/avatar_sync.c`，缓存 `/files/.muse-avatar-v1/`），成功后切换 `MUSE_AVATAR_PERSONAL`。
- **默认与账号头像互斥播放**（`muse_avatar_select`/`muse_avatar_source`），同一时刻只有一个活跃；同步时 `muse_avatar_motion_yield` 让出解码器/PSRAM。
- 个人静帧无片段：收听提示用麦克环+电平表，不动账号图。
- 账号 HD 头像派生/口型同步非一期；自定义头像包/视频头像延后。

## 播放架构：整包入 PSRAM，逐帧零文件 I/O
- `load_pack()` 把**整包一次 fread 进 PSRAM**（≤1MiB，准入门槛 free PSRAM > size + 预留），全 CRC 校验后解码器才见字节。无文件流式、无 mmap 资产路径。
- 每帧：包内指针 → memcpy ≤32KiB 进 PSRAM scratch（tinyh264 原地解逃逸，包保持不可变）→ 解码 → YUV→RGB565 进新 PSRAM 帧。**帧循环无存储读取**。
- 包内场景切换 = 解码器重开（每片段以 IDR 起），**零存储 I/O**；连续播放 = idle 循环。只有换包/换绑定才重载缓冲。
- 包格式上限：≤1MiB 总、≤6 片段、≤240 帧/片段、≤32KiB/帧、≤240×240px。
- 预算守卫：PSRAM 512K 预留 + 解码器按 SPS 实算；内部 SRAM 门槛 216 40K / 其他 48K；通话/收听态限速播放保音频 CPU；过期帧跳 RGB 输出、绝不跳预测参考。

## 存储分层
- **216 file-motion**：`MUSE_AVATAR_FILE_MOTION=y`，内置包从 `/files/potato_pack.dat` 读（files 4MiB LittleFS 已初始化），出 app 槽省约 254KB。
- **AIDOL 内嵌**（files 分区未初始化；初始化后可复用 216 配方）。
- `main/avatar_files.c` 是共享挂载 owner：**挂载失败绝不格式化有数据的分区**，只有整块全空白才自动格式化；换主人 `owner_data.c` 擦 apps/files/mg_queue。
- **TF = 冷库（远期）**：换包时拷入 PSRAM，不做逐帧读取（1-bit SDMMC ~2.5MB/s + 总线抖动不适合帧循环）；flash files 是持久 staging 层，PSRAM 是真正播放层。两板当前均未挂载 TF。