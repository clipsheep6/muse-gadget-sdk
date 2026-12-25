# 测试与验收（TESTING）

验证梯总览见 [DEV_WORKFLOW.md](DEV_WORKFLOW.md) §6。本页给各层的具体跑法与口径。
**诚实语义贯穿全层：未做不宣称通过；宿主测试绿 ≠ 上机验证。**

**例行验证 vs 按需穷举**：例行验证 = 改动模块的**定向 host 测试** + **双板构建** + **四道内存门禁**。
穷举/组合/fuzz 型用例（状态机序列全扫、选项全组合等）体量大，**按需跑**——改到相关
子系统时、或发布前——不进入每次例行验证；跳过它们不算门禁缺失，但改到对应子系统
而不跑就是发现。

## 1. host 测试（秒级，纯 C 逻辑）

```sh
cd esp32
python3 -m unittest discover -s tests -p 'test_*.py'   # IDF venv python
python3 tests/test_muse_charge_limit.py                # 单个文件
```

- 每个 `tests/test_*.py` 自带 C harness（`*_harness.c`），用系统 cc 编译后跑，
  不需要 IDF 构建；门禁脚本（`check_*budget*.py` 的 `esp_idf_size` 路径）除外。
- 产品模块覆盖（90 个 `test_muse_*.py` + 上游 harness）：充电上限状态机
  （`test_muse_charge_limit.py`）、TTS 策略/Edge/键控（`test_muse_tts_policy.py`、
  `test_muse_tts_edge.py`）、AEC 标定（`test_muse_aec_cal.py`）、反馈引擎、
  显示状态机、按键角色、离线补发、状态栏布局、降级模式 LVGL 锁
  （`test_degraded_lvgl_lock.py`）、门禁自身（`test_flash_size_gate.py`、
  `test_ram_budget_gate.py`）、token 不泄漏（`test_token_logs.py`）等。
- 上游基线清单：`tests/CORE.txt`。**归因回归前先核对基线**——个别失败可能是
  预存的，不是本次改动引入；修复预存红测试单独成 commit。

## 2. MUSE_LOCAL_TEST 本地测试台（离线固件）

- 构建：`tools/muse/board.sh build <board>-localtest`（overlay
  `devices/sdkconfig.muse-<board>-localtest`，独立 build 目录）。
- 编进 mock 接缝（`muse_local_test.c`），**生产路径不变**；无网络跑串口命令：
  `aec_play` / `aec_cal`（AEC 标定）/ `ux_mock` / `ux_tts_local` 等。
- 用途：亮屏 UX 链路、AEC 标定、音频回路——全部不需配网。
- localtest 变体关掉头像同步（`CONFIG_MUSE_AVATAR_SYNC=n`）：esp-sr AEC 之后
  4MB OTA 槽余量不足以容纳头像同步增量，且其网络被 mock。

## 3. 模拟器（LVGL 渲染截图，秒级）

```sh
cmake -S esp32/simulator -B build-sim -DSDL_X11=OFF -DSDL_WAYLAND=OFF
cmake --build build-sim --target <harness>
SDL_VIDEODRIVER=dummy ./build-sim/<harness>    # PPM 输出，venv Pillow 转 PNG
```

- 无 X11/Wayland 开发头文件的机器必须关 `SDL_X11/WAYLAND`。
- **状态栏不在模拟器主 target**：用专用 harness（`simulator/tests/` 的
  `status_bar_harness.c` / `test_status_bar.py`）。
- 模拟器 `--parallel` 全量构建在严格 C11 下可能撞 `muse_ui.c` asm 标签；
  专用 harness target 正常。

## 4. 四道构建门禁（fail-closed，board.sh 自动挂钩）

| 门禁 | 工具 | WARN / FAIL | 口径 |
|---|---|---|---|
| flash 体积 | `tools/check_flash_size.py` | ≥90% / ≥98%（超槽硬失败） | 镜像对板级 `ota_0` 槽（216 4MiB / AIDOL 8MiB），读分区 CSV |
| 内部 DIRAM | `tools/check_memory_budget.py` | >60% / >75% | S3-only；esp_idf_size（IRAM+DRAM 静态） |
| 内部 SRAM | `tools/check_ram_budget.py` | >60% / >75% | map 解析，两板共享池静态 |
| PSRAM | `tools/check_ram_budget.py` | >70% / >85% | .ext_ram 静态 + 64K 页对齐 XIP 副本；板总量 216 8MB / AIDOL 32MB |

- 阈值环境变量覆盖：`MUSE_FLASH_SIZE_WARN_PCT/FAIL_PCT`、`MUSE_DIRAM_WARN_PCT/
  FAIL_PCT/STRICT`、`MUSE_SRAM_*_PCT`、`MUSE_PSRAM_*_PCT`、`MUSE_RAM_STRICT`。
- `--boot-log FILE`（check_ram_budget）：启动日志最低 DMA free/最大块低于
  16KiB 启动地板时告警（advisory，不挂构建）。
- **静态门禁拦不住运行期 DMA 耗尽**：板级 boot DMA 探针（`muse_audio_dma_probe`）
  在音频里程碑告警；新音频路径必须 `muse_audio_dma_fits()` 预检并优雅降级
  （CODING_STANDARDS「Memory placement」）。
- 尺寸趋势（fail-open）与刷前 token 镜像校验（fail-closed）：见
  [DEV_WORKFLOW.md](DEV_WORKFLOW.md) §5。

## 5. 上机验收（人批准 + 备份门控）

- **flash + boot**：整片备份核对（尺寸+md5）→ 明确批准 → `board.sh flash`
  （前置 token 镜像校验）→ boot 日志 0 panic / 全链路起（C6 hosted 握手、
  Wi-Fi 扫描、BLE 广播、面板 UI、触摸、音频 codec + AEC ready、电量计、状态栏）。
- **台架（不需配网）**：充电安全（到档真停/无过充/掉档恢复/24h 防乒乓/停充点
  OCV 核对/中途调档/拔插再确认/失效安全）、低电关机/充电恢复、AIDOL 电量计
  I2C 定位、触摸/录放、AEC 标定（扬声器中等音量、先告知）。
- **云端验收（配网门控）**：真实云端通话、Mode A 404 回退、全双工打断、
  配对后 AEC+动画共存、TLS 16K DMA 预留实测。需机主配网 + SDK token。
- 当前待上机项的诚实清单见 [SPEC.md](SPEC.md) §12（DRAFT）。

## 6. 批次验收清单

与 CODING_STANDARDS「Review & acceptance checklist」同源：证据（file:line）
才算发现；扫兄弟位置；安全/真 bug 挡合并、风格不挡；**门禁没跑/被跳过本身是
发现**；跟进评审先核旧发现再审增量。