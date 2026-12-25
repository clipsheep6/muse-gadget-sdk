# 开发与验证工作流（DEV_WORKFLOW）

本 fork「怎么快、怎么验」的 home。环境搭建见 [ENV_SETUP.md](ENV_SETUP.md)，
测试分层见 [TESTING.md](TESTING.md)，编码规则见
[`CODING_STANDARDS.md`](../CODING_STANDARDS.md)。

## 1. 构建矩阵与迭代策略

- **2 板 × 2 配置**：`s3-216`（ESP32-S3）/ `aidol-p4`（ESP32-P4），各 release +
  localtest（`MUSE_LOCAL_TEST=1` 离线测试台）。芯片/工具链不同，各编一次省不了。
- **迭代只编 release 单板**；验收才双板 + localtest。纯 UI 改动不必编 localtest。
- 优化任务合并成统一批次：一次构建 + 一次刷机 + 一轮验收。

## 2. 快速增量路径（MUSE_INCREMENTAL）

```sh
MUSE_INCREMENTAL=1 tools/muse/board.sh build <board>
```

- 跳过 clean + 直接 `ninja -C` 热目录（无 reconfigure），门禁照跑。
  实测连续同板改 1 文件 ≈ **27s**，默认路径 ≈ 110–136s（≈4–5×）。
- **仅限同一块板连续迭代**；换板/改 sdkconfig/换 token 自动回退 clean 路径。
- 默认/clean 构建结尾会 wipe `managed_components/`，故其后**第一次**增量需
  reconfigure 恢复（~112s）；迭代期间一直用 MUSE_INCREMENTAL 才保持 27s。

## 3. ccache / ninja 纪律

- 稳定增量 build 目录，**勿 `rm -rf`**（清空=强制全量重编）。
- 跨 worktree 复用：每次构建 `export CCACHE_BASEDIR=<checkout 根>`，内容相同
  即跨 checkout 命中（累计命中可达 ~90%）。
- **configure 串行**：同一源码树并行两个 idf.py configure 会在共享 component
  manager 上竞态（`OSError: Directory not empty`）。顺序构建，ccache 让第二板
  复用第一板。
- 固定开销地板（不可压缩）：首次全量 ~2600 TU、link 17–31s（单线程 ld 合并
  ~190 静态库）、新 checkout configure ~75s、flash 物理 S3 ~13s / P4 ~44s。
  默认路径每次 wipe managed_components 是为防**跨板** component manager 竞态。

## 4. 构建裁剪（已落 / 按需）

- **A 档零风险已落**：LVGL examples/demos=n（−327 TU）+ `EXCLUDE_COMPONENTS`
  unity/cmock/esp_hid/esp_https_ota/esp_local_ctrl/protocomm/esp_https_server/
  protobuf-c（−34 TU）。合计 **−361 TU/板（≈13.6% 冷编译量），0 flash 变化**，
  双板门禁 PASS，AEC 预编译库照链。
- **审计纠正（IDF v6.0.3 事实）**：① NimBLE service 开关 **0 TU 收益**
  （CMake 无条件编译所有 service 源，Kconfig 只门控文件内代码）；
  ② esp-dsp/esp-dl/freetype 等**托管组件无法用 EXCLUDE_COMPONENTS 排除**
  （过滤跑在 component manager 追加之前，且 esp-sr 硬链 esp-dsp 库）。
- **未来按需**（暂不做）：LVGL 未用控件+主题（−25 TU/≈−42KB flash，需亮屏回归）；
  mbedtls 客户端瘦身（−10~25KB，需真机 TLS/WPA3/OTA 回归）；证书 bundle 定制
  （−~10KB，需先固定服务端 CA）；216 板 overlay 板相关长尾（至 −150 TU，仅 216；
  spiffs 头被 esp-sr 需要不能排除）。
- **明确保留**：WPA2-Enterprise、WPA3/SAE/OWE、SoftAP 代码（S3_18 热点配网依赖）。
  不可裁核心：WiFi/BLE 控制器、LVGL 核心+在用控件、mbedtls TLS 客户端、
  FreeRTOS/lwIP、littlefs、esp-sr AEC、minimp3/codec_dev/I2S、tinyh264、CJK 字体。

## 5. 尺寸趋势 + token 镜像校验

原则：**门禁 fail-closed 拦刷，趋势 fail-open 供人看；token 只打指纹、刷前校验镜像。**

- **尺寸趋势**：`tools/muse/size_trend.py`（纯标准库）。board.sh 构建成功后
  `record BUILD_DIR --board <alias>`，把 flash/内部 SRAM/PSRAM 追加进本地历史
  `build-muse-size-trend/history.jsonl`（gitignore；`MUSE_SIZE_TREND_HISTORY`
  可改指共享目录），打印与上次同配置构建的差值 + 双板差值表
  （`MUSE_SIZE_TREND_BOARDS` 可改）。抓四门禁绝对阈值漏掉的**阈下蠕变**与共享
  核心跨板副作用。**趋势绝不挂构建**；`report` 只出表，`self-test` 合成 map 自检。
- **token 指纹**：`tools/muse/sdk_token_guard.py fingerprint` 只打长度+SHA-256
  前缀，绝不打 token 本身（fail-open）。
- **刷前镜像校验**：`sdk_token_guard.py image BUILD_DIR`（fail-closed）：build
  sdkconfig 的 token 须等于碎片文件的；配置了 token 则镜像必须含该 token；
  未配置则镜像不得含任何 `mgst_` token。不符拒刷。
- 固件不 log token（`tests/test_token_logs.py` 钉死）；无遮罩串口 monitor 依赖此。

## 6. 验证梯（由快到慢、由离线到联网）

1. **host 测试**（秒级）：`python3 -m unittest discover -s tests -p 'test_*.py'`。
   例行验证跑改动模块的定向测试即可；穷举/组合/fuzz 型用例按需（改到相关子系统）
   或发布前跑，不进入每次例行验证（见 TESTING 开头口径）。
2. **sim 截图**（LVGL 渲染 <0.1s vs flash+boot 60–110s/板）：见 TESTING §3。
3. **构建 + 四门禁**：board.sh 挂钩，rc=0 即全过；另跑 fail-open 尺寸趋势。
4. **flash + boot**：人批准 + 备份门控；0 panic / 全链路起。
5. **上机台架**（不需配网）：充电安全、低电关机/充电恢复、电量计 I2C、触摸/录放。
   长项（24h 充电防乒乓 soak、OCV 标定）天然耗时。
6. **云端验收（配网门控）**：需配网 + SDK token。真实云端通话、Mode A 404 回退、
   全双工打断、AEC 标定、TLS 16K DMA 预留实测。**此步之前都不需配网，可一批改完验完。**

## 7. 评审 / 批次验收

与 [`CODING_STANDARDS.md`](../CODING_STANDARDS.md)「Review & acceptance
checklist」同源：无证据（file:line + 输入→路径→错误结果）不算发现；扫兄弟
位置不只修单点；安全/真 bug/易缺陷代码挡合并，风格永不挡；nit ≤5；
**缺失/跳过/失败的检查本身是发现**（未做不宣称通过）；跟进评审先核旧发现再审增量。

## 8. 上游修复采纳（近期）

按 [FORK_WORKFLOW.md](FORK_WORKFLOW.md) §2 流水线 cherry-pick 的上游修复（保留出处，上游合并后整笔 drop）：
- **上游 #739**：延迟 BLE 断开现在绑定到它被请求的那条链路（`ble_server_delayed_disconnect(link, ms)`），不再误断别的连接；无会话的配网失败会丢掉它正在处理的那条链路（先读链路再清存储）。
- **上游 #928**：关机/重启时停掉应用正在播的声音，并拒绝新的播放请求。