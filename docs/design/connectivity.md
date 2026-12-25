# 连接设计（Wi-Fi / BLE / C6 / TF）

需求：[../PRD.md](../PRD.md) FR-11；实现：[../SPEC.md](../SPEC.md) §8.7；架构：[../DESIGN.md](../DESIGN.md) §8。

## Wi-Fi 主路，BLE 仅配网
- Wi-Fi 承载云会话/TTS/NTP/OTA——设备命脉。
- BLE 承载：①配网（Wi-Fi 凭证 + Muse token，provision_v2）②community pairing（无厂商凭证配对，P-256 ECDH+HKDF-SHA256，App「Allow community devices」开关控制）。**都是一次性**（setup/re-setup），非周期。
- **216 路线 A（已定案）：BLE 仅配网**。lazy-BLE（上游 #364 白名单）：已配网启动不再早起 BLE 控制器（省约 41K 内部 DMA）；配网后释放控制器内存；helper 栈入 PSRAM（#384）。重配网走 Settings「Re-provision」行（二次确认）→ 重启进 setup。**铁律：`esp_bt_mem_release` 后绝不原地 re-init**（连续块已碎片化），一律重启。
- 恢复入口 = **SAFE + Settings 行**：SAFE 保留 BLE 配网 + `device.list_vms/set_vm/reset_vm/unpair` → 换绑/重配网不需要刷机。组合键入口曾引入后回退（时序脆弱且与 SAFE 重复）。
- NimBLE host 内存在 PSRAM；Wi-Fi 静态 TX 缓冲保持 8（性能优先）。
- 残余 opt-in：设置「Phone companion」开关 → Muse 命令/状态服务到下次重启；无持续音频/DFU/beacon 角色。

## AIDOL：射频在 C6
- P4 无射频；Wi-Fi/BT 全在 ESP32-C6，经 ESP-Hosted SDIO slot1 4-bit（复位 GPIO54）；P4 本地 BT 控制器禁用，NimBLE 经 hosted VHCI。
- host 2.12.13 ↔ slave 2.12.8 握手已验证（AP 扫描 + BLE 广播）；可选升 slave 使主从一致（非必须）。
- **hosted 路径不做 `mem_release`**（控制器内存在 C6，216 的释放杠杆不适用）；hosted SDIO mempool 放 PSRAM。

## SoftAP 配网兜底（加固完成，宏保持关）
- 上游 #886 六项评审问题核实本 fork 已正确 + 补齐三项宿主回归（recv 时限/热点关闭恢复省电/灭屏中途加入不取消），test-only。
- `CONFIG_MUSE_WIFI_PORTAL` 默认 n 且门控 S3_18 板；两产品板未编译 → 当前 RAM 成本 0。
- **启用延后到 BLE 配网实机确认可靠**；届时放宽板依赖 + 测两板内存增量 + 上机验证。启用后 portal 按需瞬态（~8–9K PSRAM 会话 + AP/DHCP 缓冲，≤3 分钟窗，零待机成本）；不解决 Portal 认证（可达性探测仍必需）。
- 配网模式按键切换（BLE↔SoftAP）随启用评估一起落地，当前产品镜像不可切换。

## 配网体验要点（FR-11）
成功判据 = Wi-Fi 连通且互联网可达（captive-portal 探测）；Portal 拦截明示 + 显示 MAC；失败分类（密码错/无互联网/云不可达/超时）分别提示；单手机顺序配网（重试窗 ≥60s）；不在系统蓝牙配对（App 内连接，`sm_bonding=0`）；动态二维码；状态全程可见；凭据 NVS 持久化重启续配；配网与云激活分步。

## TF 卡（两板均未挂载）
- 216：1-bit SDMMC @20MHz（D1–D3 未接），封顶 2.5MB/s；S3 SDMMC 不能 DMA PSRAM → ≤8K 内部瞬时 bounce；启用 ≈60–90K flash。Class 10/U1 足够，U3/V30 浪费。
- AIDOL：SDMMC slot0 四线硬件在（与 hosted slot1 不冲突），未挂载。
- 定位 = 冷资产层（头像冷库等远期），非性能层；见 [avatar.md](avatar.md)、[memory-budget.md](memory-budget.md)。