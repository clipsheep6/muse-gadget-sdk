# OTA 与定制版升级

需求：[../PRD.md](../PRD.md) FR-10；实现：[../SPEC.md](../SPEC.md) §9.2；代码：`main/ota.c`、`main/https_redirect.c`、`muse_gadget_ble/mg_smp_esp.c`。

## SDK 提供的升级能力
- **Wi-Fi HTTPS OTA**：`ota.c` 自研下载器（保留验签）；HTTPS-only，重定向经统一环 `main/https_redirect.c`（相对 Location 按 RFC 3986 解析，离开 https 即拒，绝不日志整 URL）。触发：配网带 ota_url / 配对 BLE 客户端 `device.ota` / 产品扩展 `app_start_remote_ota`。
- **BLE SMP OTA**：`MUSE_GADGET_BLE_SMP`（随 BLE 音频默认 y，不依赖 HOMEHUB_OTA_ENABLED）；Muse App / web 上传器 / `tools/mg_ble_client.py dfu` 触发；上传需 token 证明或按键确认。
- **回滚**：`ROLLBACK_ENABLE=y` + 启动健康标记；新固件启动失败自动回滚旧槽并告知用户。

## 定制版保护
- **gadget 构建默认拒绝一切 Wi-Fi OTA**（`MUSE_GADGET_WIFI_OTA_SAME_BOARD=n`）→ 官方镜像天然覆盖不了定制；开了也只收镜像头点名本板的镜像。
- 普通构建 Wi-Fi OTA 默认开，`force=true` 可绕版本门——**签名用入库共享 dev 密钥（公开），Secure Boot eFuse 未烧**。
- **发布前必须换私有签名密钥**（现 dev 密钥公开，force + 公开密钥 = 官方可覆盖）。换钥后官方镜像验签不过，定制受保护。
- 可禁用：`HOMEHUB_OTA_ENABLED=n` 关死 Wi-Fi OTA（SMP 不依赖）；连 SMP 也关则只剩 USB。

## 本地定制升级路径
- USB：`tools/muse/board.sh flash <board> PORT`（人批准 + 备份门控 + 刷前 token 镜像校验）。
- gadget 构建：`mg_ble_client.py dfu` 推自建（board.sh 自动打 MCUboot 信封）；**dfu 默认拒发含 SDK token 的镜像**（防 BLE 明文泄 token），bench 用不含 token 构建。
- 非 gadget：经 BLE `device.ota` 指向自建 HTTPS URL 本地 Wi-Fi 推送。
- **定制固件完全可以自更新。**

## FR-10 失败处理
低电暂缓更新并提示；更新失败给可理解提示 + 重试入口；启动失败自动回滚 + 告知（`muse_recovery.c` + `ota.c`）。同一 URL 的失败结果回报给下次请求，换 URL 可重试。

## 分区约束
双 OTA 槽 + 回滚保留（216 各 4MiB / AIDOL 各 8MiB）。**单槽省空间但 Wi-Fi+SMP OTA 全失效**（都写另一槽）+ 无回滚，不值。**OTA 保留分区表**——旧表升级来的板没有新分区，改表必须 USB 重刷。分区明细见 [memory-budget.md](memory-budget.md)。