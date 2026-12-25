# 环境搭建（ENV_SETUP）

适用：本 fork 的双板固件开发（`s3-216` / `aidol-p4`）。约定 `$MUSE_ROOT` =
工作区根目录（存放 checkout、ESP-IDF 工具链与缓存）；仓库内路径相对仓库根。

## 1. ESP-IDF v6.0.3（唯一支持版本）

- 推荐**工作区本地**安装工具链：`IDF_TOOLS_PATH=$MUSE_ROOT/.espressif`，
  IDF 本体放 `$MUSE_ROOT/esp-idf-v6.0.3`。上游其它板档可能引用别的 IDF 版本；
  本 fork 的产品构建一律 v6.0.3。
- 激活脚本 `$MUSE_ROOT/env.sh`（自行维护，不入仓）：source IDF 的 `export.sh`
  并导出下节 ccache 变量。激活后 `idf.py`、IDF venv python 在 PATH。
- IDF venv python（`$IDF_TOOLS_PATH/python_env/idf6.0_py*_env/bin/python`）自带
  构建所需模块；host 测试与门禁脚本用它跑（需要 `esp_idf_size`）。

## 2. ninja + ccache（构建提速，详见 DEV_WORKFLOW）

```sh
# ninja 装进 IDF venv
$IDF_TOOLS_PATH/python_env/idf6.0_py*_env/bin/pip install ninja
# ccache：静态二进制（4.12+）放进同一 venv bin，激活后在 PATH
```

env.sh 中导出（值按机器调整）：

```sh
export IDF_CCACHE_ENABLE=1
export CCACHE_DIR=$MUSE_ROOT/.ccache
export CCACHE_COMPILERCHECK=content
export CCACHE_NOHASHDIR=1
export CCACHE_SLOPPINESS=include_file_mtime,include_file_ctime
export CCACHE_MAXSIZE=8G
# 每个 checkout/worktree 构建前：
export CCACHE_BASEDIR=<该 checkout 根>   # 跨 worktree 命中
```

idf.py 检测到 ninja 即用 Ninja 生成器，无需额外参数。

## 3. 构建入口与 overlay 体系

```sh
cd esp32
tools/muse/board.sh build s3-216       # 或 aidol-p4 / <board>-localtest
tools/muse/board.sh dir <board>        # 打印 build 目录
```

- 配置叠加：`devices/sdkconfig.muse`（产品共享）→ `devices/sdkconfig.muse-<board>`
  （板级）→ localtest 变体再叠 `devices/sdkconfig.muse-<board>-localtest`。
- build 目录：`build-muse-<profile>[-localtest]`（gitignore 覆盖）。
- 板级 Kconfig 选择：`CONFIG_MUSE_BOARD_WAVESHARE_S3_216` /
  `CONFIG_MUSE_BOARD_AIDOL_P4`；板文件在 `components/muse/boards/`。
- 构建后自动：四门禁（fail-closed）+ 尺寸趋势（fail-open）+ token 指纹打印。

## 4. SDK token（树外，永不入仓）

- 碎片文件 `~/.config/muse-gadgets/sdkconfig.sdk_token`（0600），单行
  `CONFIG_GADGET_SDK_TOKEN="mgst_…"`；`MUSE_SDK_TOKEN_FRAGMENT` 可改指，置空=无 token。
  token 从 gadgets.muse.ai（Account > SDK tokens）生成。
- `board.sh` 在构建输出中掩码 token；`tools/muse/sdk_token_guard.py fingerprint`
  只打长度+SHA-256 前缀；`image BUILD_DIR` 刷前校验镜像内 token 与配置一致
  （fail-closed）。固件不 log token 字符（`tests/test_token_logs.py` 钉死）。
- 也可刷机后经串口 console `>sdk_token=mgst_…` 写入 NVS。
- **含 token 的镜像是秘密**：不复制进共享/归档目录，不入仓。

## 5. 串口与刷机前提

- 216：S3 原生 USB-CDC（典型 `/dev/ttyACM0`）；AIDOL：CH340 USB-UART（典型
  `/dev/ttyUSB0`）。串口独占：同一时刻只一个读者；刷机/抓日志前先停掉活的 monitor。
- Linux 串口权限：加入 `dialout` 组（或 `sg dialout -c "…"`）；不需要 sudo。
- **备份门控**：任何写 flash 前确认整片备份存在且尺寸+md5 核对过；刷机必须
  人工明确批准。`board.sh flash` 前置 token 镜像校验。
- CH340 板（AIDOL）被动抓日志时注意 DTR/RTS 自动复位电路：强制 run-state
  （`dtr=False, rts=False`）否则芯片被按在复位/bootloader。

## 6. 模拟器（可选，UI 秒级验证）

```sh
cmake -S esp32/simulator -B build-sim -DSDL_X11=OFF -DSDL_WAYLAND=OFF
cmake --build build-sim --target <harness>
SDL_VIDEODRIVER=dummy ./build-sim/<harness>   # 输出 PPM，用 venv Pillow 转 PNG
```

无 X11 开发头文件的机器关掉 SDL_X11/WAYLAND；截图用 `SDL_VIDEODRIVER=dummy`。
状态栏不在模拟器主 target 里，用专用 harness（见 TESTING）。