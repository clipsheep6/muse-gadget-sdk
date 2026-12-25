# 用户旅程

需求：[../PRD.md](../PRD.md) §5/附录 C；状态机实现：[../SPEC.md](../SPEC.md) §5；交互模型：[interaction-model.md](interaction-model.md)。

## 旅程总览
开箱 → 配网（一次性：BLE 配对 + Wi-Fi + token）→ 日常回合（唤醒 → LISTENING → THINKING → SPEAKING → IDLE）→ 亮屏 UI / 灭屏音频（第二期）→ 通知（第二期）→ 充电/低电 → 错误/恢复 → 重置/解绑。

## 状态机（真实代码态）
- 回合态 `muse_mode_t`：BOOT("Waking up") / IDLE("Ready") / LISTENING(环+电平表) / THINKING(spinner) / SPEAKING(字幕/语音) / ERROR / OFF("Goodbye")。
- Link 态：BOOT/UNPAIRED/PAIRING/CONFIRM/CONNECTING/ONLINE/OFFLINE/ERROR。
- asleep 标志 + presence（Working/Needs approval/Out of credits）。
- 唤醒：主键（216 KEY3/BOOT；AIDOL mode 键）；216 PWR 不能唤醒（IRQ 未接，须说明）；IMU 抬腕第二期。
- 睡眠：idle ≥120s → 灭屏；电池下浅睡 + Wi-Fi 打盹（约 2min 静默断网，重连以秒计——第二期可靠性项）。

## 关键旅程段
1. **开箱配网**：上电出配网引导（AIDOL 未配网长按主键进入）→ 手机 App 扫码 → 两屏配对码确认 → 选 Wi-Fi 输密码 → 连上 Muse。成功判据 = Wi-Fi 连通**且互联网可达**（Portal 认证网明示 + MAC）；失败分类提示 + 重试；单手机「先提交再开热点」顺序流程（重试窗 ≥60s）。详见 [../SPEC.md](../SPEC.md) §8.7。
2. **日常回合（亮屏，模式 B）**：按住主键 → 即时环亮 + 上升提示音（开麦前播完）→ 说话 → 松手「等 Muse」→ 语音回复 + 持久字幕 → 边缘滑调音量 → 单击打断（AEC 就绪后可开口插话）→ 回待机 → 超时灭屏。
3. **模式 A 通话（账号开通）**：预拨指示 → 轻按发起（双击窗防误拨）→ 通话中再按挂断、按住留言；AUTO 试探 404 回退 B。
4. **充电/低电**：216 充电状态可见 + 充电保护（默认 90%）；AIDOL 充电态未知（硬件无线）。低电两档警告 + 危急关机（216 真关机；AIDOL 深睡 + 充电恢复）。
5. **错误/离线/更新失败**：可理解提示 + 恢复办法；离线回合 RAM 补发（诚实「可能已发送」）；OTA 失败可重试、启动失败自动回滚；UI 死掉进 SAFE 换绑/重配网。
6. **重置/解绑**：清除本地数据（保留账号/网络/设置）vs 恢复出厂 = 解绑（全清）——两个独立入口，见 [../SPEC.md](../SPEC.md) §6.3。

## UX 原则
每态必有非面板可感知反馈（音频优先）；状态转移可预测（按键语义按状态表）；声音主反馈、屏幕可选增强；错误可恢复有引导；默认形态可设、亮灭自动、状态可感知；不静默断网/丢回复。亮屏/灭屏是两条独立旅程，分期以 PRD §9 为唯一权威（第一期亮屏端到端，第二期灭屏旅程独立设计不返工）。