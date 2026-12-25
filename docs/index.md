# 接手指南（taking-over entry）

> **EN summary.** Start here when taking over this fork. Environment: ESP-IDF
> v6.0.3, workspace-local activation, ninja + ccache. Build:
> `esp32/tools/muse/board.sh build <s3-216|aidol-p4>` — four memory gates run
> after every build (flash 90%/98% of the OTA slot; internal DIRAM 60%/75%;
> internal SRAM 60%/75%; PSRAM 70%/85%). Fast same-board iteration:
> `MUSE_INCREMENTAL=1`. Test ladder: host unittest → simulator → build+gates →
> human-approved backup-gated flash → bench → cloud acceptance. The SDK token
> stays outside the tree; never log or commit it. Rules:
> [`CODING_STANDARDS.md`](../CODING_STANDARDS.md); upstream subsystem bible:
> [`esp32/AGENTS.md`](../esp32/AGENTS.md).

本页是接手本 fork 的第一站。约定：`$MUSE_ROOT` = 工作区根（含 `muse-gadget-sdk/`
checkout 与 ESP-IDF 工具链）；仓库内路径相对仓库根。

## 1. 环境（详见 [ENV_SETUP.md](ENV_SETUP.md)）

- ESP-IDF **v6.0.3**（唯一支持版本），工作区本地安装；激活脚本 `$MUSE_ROOT/env.sh`
  设置 `IDF_TOOLS_PATH` 并导出工具链。
- ninja（IDF venv pip）+ ccache（静态二进制放 venv bin）；ccache 环境变量见
  ENV_SETUP §3。
- SDK token 在树外 `~/.config/muse-gadgets/sdkconfig.sdk_token`（0600，单行
  `CONFIG_GADGET_SDK_TOKEN="mgst_…"`）。**绝不入仓、绝不打印、含 token 的镜像不外传。**

## 2. 双板总览

| | s3-216 | aidol-p4 |
|---|---|---|
| 硬件 | Waveshare ESP32-S3-Touch-AMOLED-2.16 | PDTECH AIDOL badge（ESP32-P4 + C6） |
| 芯片/主频 | ESP32-S3 | ESP32-P4 @360MHz + C6（Wi-Fi/BLE via ESP-Hosted） |
| 屏 | 2.16″ 480×480 AMOLED（CO5300，QSPI） | 1.8″ 360×360 圆 AMOLED（JD9855，单 lane MIPI-DSI） |
| 内存 | 8MB PSRAM / 16MB flash | 32MB PSRAM / 32MB flash |
| OTA 槽 | 4MiB ×2 | 8MiB ×2 |
| 电源 | AXP2101（充电可控：充电保护 FR-07）+ PCF85063 RTC | CW2015 电量计（无充电状态线）+ TP4057 自主充电 |
| 按键 | PWR + BOOT（触摸） | 单 BOOT 键（触摸） |
| 音频 | ES8311 + ES7210，MIC3 硬件回声参考 | ES8311 + ES7210，MIC3 硬件回声参考 |
| 串口 | 原生 USB-CDC（典型 /dev/ttyACM0） | CH340 USB-UART（典型 /dev/ttyUSB0） |
| 板档 | [boards/216.md](boards/216.md) | [boards/aidol.md](boards/aidol.md) |

共享产品核（UI/语音 loop/设置/状态机）逐字节一致；差异全部经 `muse_board_t`
钩子落在板文件。架构见 [DESIGN.md](DESIGN.md)。

## 3. 构建 / 刷机 / 测试命令

```sh
cd esp32
tools/muse/board.sh build s3-216            # release，构建后自动跑四门禁+尺寸趋势
tools/muse/board.sh build aidol-p4
tools/muse/board.sh build s3-216-localtest  # MUSE_LOCAL_TEST 离线测试台变体
MUSE_INCREMENTAL=1 tools/muse/board.sh build s3-216   # 同板热增量 ~27s（换板/改配置自动回退）
tools/muse/board.sh flash s3-216 PORT       # 人批准 + 备份门控 + 刷前 token 镜像校验
python3 -m unittest discover -s tests -p 'test_*.py'  # host 测试（IDF venv python）
```

- 迭代只编 **release 单板**；验收才双板 + localtest。
- 稳定增量 build 目录，勿 `rm -rf`；configure 串行（防 component manager 竞态）。
- 刷机前必须有整片 flash 备份（尺寸+md5 核对）；**未经明确批准不刷**。
- 细节：[DEV_WORKFLOW.md](DEV_WORKFLOW.md)、[TESTING.md](TESTING.md)。

## 4. 四道构建门禁（fail-closed，board.sh 自动挂钩）

| 门禁 | 工具 | WARN / FAIL | 口径 |
|---|---|---|---|
| flash 体积 | `tools/check_flash_size.py` | ≥90% / ≥98%（超槽硬失败） | 镜像对板级 `ota_0` 槽（216 4MiB / AIDOL 8MiB），读分区 CSV |
| 内部 DIRAM | `tools/check_memory_budget.py` | >60% / >75% | S3-only；esp_idf_size 口径（IRAM+DRAM 静态） |
| 内部 SRAM | `tools/check_ram_budget.py` | >60% / >75% | map 解析，两板共享池静态 |
| PSRAM | `tools/check_ram_budget.py` | >70% / >85% | .ext_ram 静态 + 64K 页对齐 XIP 副本；板总量 216 8MB / AIDOL 32MB |

阈值可用环境变量覆盖（`MUSE_FLASH_SIZE_WARN_PCT` 等，见各工具 `--help`）。
另有两道**非门禁**工具：尺寸趋势（fail-open，抓阈下蠕变）与刷前 token 镜像校验
（fail-closed 拦刷）——见 [DEV_WORKFLOW.md](DEV_WORKFLOW.md) §5。
运行期 DMA 耗尽由板级 boot DMA 探针告警（静态门禁拦不住运行期分配）。

## 5. 验证梯（由快到慢）

1. host 测试（秒级，纯 C 逻辑 + harness）→ 2. 模拟器截图（LVGL 渲染）→
3. 构建 + 四门禁 → 4. flash + boot（0 panic）→ 5. 上机台架（不需配网）→
6. 云端验收（需配网 + token）。**未做不宣称通过。**

## 6. 文档地图与规则

- 编码/fork 规则：[`CODING_STANDARDS.md`](../CODING_STANDARDS.md)（必读）。
- 上游子系统圣经：[`esp32/AGENTS.md`](../esp32/AGENTS.md)；板级移植配方：
  [`esp32/devices/AGENTS.md`](../esp32/devices/AGENTS.md)。
- 产品需求/规格/架构：[PRD.md](PRD.md) / [SPEC.md](SPEC.md) / [DESIGN.md](DESIGN.md)
  （DRAFT，定稿权在机主）。
- 设计笔记与板档：见 [README.md](README.md) 索引。
- 上游同步：[FORK_WORKFLOW.md](FORK_WORKFLOW.md)。push 只去 fork remote；
  `origin`（上游）永不可推。