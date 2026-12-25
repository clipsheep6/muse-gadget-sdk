# 可扩展能力三档

上游 SDK 的能力面按「启用成本」分三档。本页是扩展决策的地图；预算约束见 [memory-budget.md](memory-budget.md)。产品一期已把多数第二档项做成产品功能（标注如下）。

## 第一档：改配置就能编（依赖已满足）
- **实时语音通话** `MUSE_REALTIME_VOICE`（需账号开通）——**一期已开**（Mode A，AUTO 试探 + 手动覆盖）。
- **TTS 语音回复**（provider 钩子 + minimp3 + 扬声器）——**一期已做**（Edge 默认 + 键控 Azure 编译门控，见 [tts.md](tts.md)）。
- **头像同步/动画**（tinyh264，包存 files）——**一期已做**（默认土豆 + 账号 opt-in，见 [avatar.md](avatar.md)）。
- **中文字幕/界面**（Noto CJK 子集 + 运行时中英）——**一期已做**。
- 蓝牙音频 SBC/LC3（+Opus ≈80K）：手机桥接非独立终端路径；离线队列用空闲 mg_queue；BLE SMP OTA 随其默认开。产品未开。
- 唤醒词 `MUSE_WAKEWORD`：模型 23K + 14K 内部 RAM + 8–9% CPU，麦克风常开续航大降；**默认关**（opt-in）。
- WASM 应用 `MUSE_APPS`：≈320K，apps 2M + files 4M，每 app ≤256K/≤2M PSRAM；走用户自己的 VM + USB sideload，无公共商店。产品未开。
- emoji（≈150K）、mirror（USB 投屏，开发演示工具）、主题等。
- **内存挪 PSRAM 两开关：任何扩展的前置步骤**（已开）。

## 第二档：硬件在，要补代码（多数已兑现）
- **RTC PCF85063**——**已写驱动**（`boards/pcf85063.c`，216 断电保时）。
- **软件/硬件 AEC**——**已做**（MIC3 硬件回采 + esp_aec 直连，见 [aec.md](aec.md)；增益待标定）。
- **充电保护 + 低电关机**——**已做**（216 充电上限状态机 + 两板低电策略，见 [charge-protection.md](charge-protection.md)）。
- **抬腕亮屏/翻面静音**：216 QMI8658 + 驱动在，Kconfig 锁其它板；放开 + 板钩子 + 唤醒功耗预算（第二期）。AIDOL 无 IMU。
- **TF 卡**：硬件在，`bsp_sdcard_mount` 从未调用；挂载 + 播放器/资产库需补代码（远期冷资产层）。
- 手机视频投屏 `MUSE_VIDEO`：板文件缺 `draw_frame`，直接开会黑屏；与蓝牙音频内部 RAM 互斥。产品不做。

## 第三档：做不了 / 故意关
- 摄像头：两板均无。
- 自动亮度：两板均无环境光传感器。
- 硬件音量键：两板均无（软件路径：控制栏/边缘滑）。
- 安全启动/flash 加密：故意关，保持可重刷（发布前换私有签名密钥仍必须，见 [ota.md](ota.md)）。

## 字体选择（已定）
日常中文用抗锯齿 Noto Sans SC Medium（16px 子集：3500 一级字 + UI 并集，平滑且省）；Unifont 1-bit 点阵仅在全字符覆盖/墨水屏场景考虑。生僻字显示占位框（`LV_USE_FONT_PLACEHOLDER`），进一步子集化属机主决策。