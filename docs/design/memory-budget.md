# 内存 / flash 预算与门禁

实现门权威：[../SPEC.md](../SPEC.md) §9；构建实践：[../DEV_WORKFLOW.md](../DEV_WORKFLOW.md)。本页是现行约束与预算口径的 home（历史实测快照不在此重复）。

## 资源分层（216 视角，AIDOL 同理但宽裕）
- **内部 SRAM（216 512K / AIDOL 768K HP）**：最紧资源。DMA/ISR/cache-off 代码/可写热点必须在此。编译期静态余量是假象——**运行期 DMA 堆才是真约束**（Wi-Fi 连接瞬间再掉约 6KB）。
- **PSRAM（216 8MB octal / AIDOL 32MB）**：运行态代码/常量（XIP-from-PSRAM）+ 大缓冲泄压池。216 XIP 实占约 3.875MiB（启动拷入代码+rodata），空闲约 1.44MiB 量级（配网前 boot 口径）。
- **flash（216 16MB / AIDOL 32MB SPI NOR）**：仓库——只读资产 + 镜像。NOR 可 mmap 只读（XIP），当不了可写 RAM。216 故意 XIP-from-PSRAM（`SPIRAM_XIP_FROM_PSRAM=y` + FETCH_INSTRUCTIONS + RODATA）：避免 flash XIP 与 PSRAM 数据争 cache、flash 写时 cache-off stall。

## 四道构建门禁（fail-closed，board.sh 构建后自动）
| 门 | 脚本 | WARN / FAIL | 口径 |
|---|---|---|---|
| flash 体积 | `tools/check_flash_size.py` | ≥90% / ≥98%（超槽硬失败） | 镜像对板级 `ota_0` 槽（216 4MiB / AIDOL 8MiB），读分区 CSV |
| 内部 DIRAM | `tools/check_memory_budget.py` | >60% / >75% | S3-only，esp_idf_size（IRAM+DRAM 静态） |
| 内部 SRAM | `tools/check_ram_budget.py` | >60% / >75% | map 解析，两板共享池静态 |
| PSRAM | `tools/check_ram_budget.py` | >70% / >85% | .ext_ram 静态 + XIP 副本按 64KB MMU 页取整；板总量 216 8MB / AIDOL 32MB |

阈值环境变量可覆盖；`MUSE_*_STRICT=1` 时 WARN 也退出非零。
**静态门拦不住运行期分配/碎片**（216 曾在静态 56.75% 健康值下音频 init 重启循环，根因=内部 DMA 堆耗尽）→ 必须配运行期层：
- `muse_audio_dma_probe()` 音频里程碑探针：largest DMA block < 16KiB（TLS TX 储备）→ 一次性告警，不 crash。
- 每条新音频路径强制 `muse_audio_dma_fits()` 预检，不够拒绝并稍后重试，绝不带病启用 I2S。
- 最坏负载上机门（T-13）：TTS 播放+头像+AEC 插话+Wi-Fi 重连并发的内部堆最低值/最大 DMA 块/栈水位。

**门禁之外的构建工具**：刷前 token 镜像校验（fail-closed）+ 尺寸趋势（fail-open，抓阈下蠕变）——见 [../DEV_WORKFLOW.md](../DEV_WORKFLOW.md) §5。

## PSRAM 开关（共同地基）
- `MUSE_STATIC_BUFFERS_IN_PSRAM=y`：静态 .bss 挪 PSRAM（linker.lf 显式路由；实测降约 21.8K 内部）。
- `MUSE_STACKS_IN_PSRAM=y`：任务栈挪 PSRAM（约 34.8K；TCB 留内部；flash-mmap 任务 OTA/console/input/worker 必须内部）。
- `HOMEHUB_SETUP_TASKS_IN_PSRAM=y`：配网 helper 栈。
- **必须留内部**：I2S DMA（驱动写死内部）、LVGL 条带（挪 PSRAM 需 46KB bounce）、ISR 栈、BLE blob、flash-write 基础设施、SDMMC DMA。
- **AIDOL 红旗**：保住 `MUSE_STATIC_BUFFERS_IN_PSRAM=y` + `SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y`，否则约 51K muse 静态回落内部。

## 216 内存杠杆（已用尽次序）
栈入 PSRAM（~34.8K）→ helper 栈入 PSRAM（上游 #384）→ **lazy-BLE**（上游 #364 白名单 + 配网后释放 BLE 控制器，~41K 内部 DMA；另 16.6K IRAM 需编译期裁剪）→ **lazy-AEC**（配网期推迟音频/AEC init，~28K 内部 DMA 留给头像解码，配网后首次语音读写重试）。
铁律：`esp_bt_mem_release` 后绝不原地 re-init（连续块已碎片化），重配网走 reboot/软停。

## 功能增量参考（内部占用，多数缓冲已 PSRAM）
TTS ~0–1K（512K MP3+流缓冲全 PSRAM）；头像短片 ~6.5–7K（6K 解码栈内部 SIMD 不被栈开关挪）；唤醒词 14K（+续航大降，默认关）；BLE 音频 ~10–13K；Wi-Fi 实时语音 ~0–2K。头像解码门槛：内部空闲 ≥40K（216）/48K（其他）+ PSRAM ≥1.75MiB。

## flash 预算口径
- 分区：216 双 4MiB OTA 槽 + nvs 48K + apps 2M + files 4M + mg_queue 1856K；AIDOL 双 8MiB 槽，余同几何。**OTA 不重写分区表，改表须 USB 重刷**；单槽省空间但 OTA/回滚全失效，不值。
- 实测参考（file-motion + esp_aec 直连基线时点）：216 release ≈3,543,040 B = 槽 84.47%（DIRAM 48.98%）；AIDOL ≈4,001,792 B = 槽 47.71%（DIRAM 28.53%）。**最新值以 board.sh 门禁输出为准**。
- 大户：字体（Noto CJK16 子集 + zh_28/20 + Montserrat）是 216 第一大项；合并字符串池 ~220K（尺寸工具曾误归 esp_stdio「locale」——libc 实为 picolibc，无 locale 表可裁）。
- **esp-dl 是比字体更大的单项杠杆，已用换实现解决**：完整 esp-sr AFE 使 bin +2.36MB（NS/VAD/WakeNet 关闭仍链接模型库）→ 两板弃完整 AFE 改 esp_aec 直连；release 门 `tests/test_mic3_release.py` 断言 map 无 esp-dl/wakenet。

## 裁剪 verdict（现行）
- **已落 A 档零风险**：LVGL examples/demos + 未用内置组件排除，−361 TU/板，0 flash 变化（[../DEV_WORKFLOW.md](../DEV_WORKFLOW.md) §4）。
- 浮点 printf 不可裁（设置 UI/诊断在用）；Wi-Fi/BT 保留（配网/OTA/语音）；在用字体全被引用不可裁。
- 保 -O2（PERF）+ INFO 日志：flash 不紧，-Os/降日志省的是不缺的 flash，亏吞吐/诊断。
- 按需未来项：LVGL 未用控件+主题（−42K flash，需亮屏回归）、mbedtls 客户端瘦身（需真机 TLS/WPA3/OTA 回归）、证书 bundle 定制、216 板 overlay 长尾。
- TF = 冷资产层非性能层：216 1-bit SDMMC @20MHz 封顶 2.5MB/s，S3 不能 DMA PSRAM（≤8K 内部 bounce）；启用 ≈60–90K flash。两板当前均未挂载。