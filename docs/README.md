# Muse 产品 fork 文档索引

> **EN summary.** This is the product-documentation home of the `muse-product`
> fork of `meta/muse-gadget-sdk`: requirements (`PRD.md`), implementation spec
> (`SPEC.md`), architecture (`DESIGN.md`), per-topic design notes (`design/`),
> board notes (`boards/`), and the fork/build/test workflow guides. Upstream
> subsystem documentation remains in [`esp32/docs/`](../esp32/docs/) (English);
> this tree documents the fork's product layer. Chinese is the drafting
> language; key entry pages carry short English summaries. Documents marked
> DRAFT await the owner's finalization.

本目录是 fork 产品层文档的**唯一 home**（single home）。分工：

- **上游子系统文档**：[`esp32/docs/`](../esp32/docs/)（英文，原样保留）——头像渲染、
  电源测量、Wi-Fi portal、软件 AEC 等机制细节。本目录不重复，只链接。
- **上游板档**：[`esp32/devices/`](../esp32/devices/)（英文）——含本 fork 新增的
  [`aidol-p4.md`](../esp32/devices/aidol-p4.md)。
- **产品层**（本目录）：需求、规格、架构、设计决策、板级产品行为、工作流。

## 入口

| 文档 | 内容 | 状态 |
|---|---|---|
| [index.md](index.md) | 接手指南：环境/命令/四门禁/双板总览/文档地图 | 现行 |
| [PRD.md](PRD.md) | 产品需求（18 条 FR，分期与验收） | DRAFT v1.0.1 待定稿 |
| [SPEC.md](SPEC.md) | 实现规格（FR → 技术设计追溯） | DRAFT v1.0.1 待定稿 |
| [DESIGN.md](DESIGN.md) | 架构总览：共享产品核 × 板级 BSP | DRAFT v1.0.1 待定稿 |
| [FORK_WORKFLOW.md](FORK_WORKFLOW.md) | fork 分支模型与上游同步工作流 | 现行 |
| [DEV_WORKFLOW.md](DEV_WORKFLOW.md) | 构建提速、裁剪、验证梯、尺寸趋势/token 校验 | 现行 |
| [TESTING.md](TESTING.md) | host 测试/本地测试台/模拟器/四门禁/上机验收 | 现行 |
| [ENV_SETUP.md](ENV_SETUP.md) | ESP-IDF v6.0.3 环境、board.sh、overlay、token | 现行 |

## 设计笔记（design/）

[interaction-modes](design/interaction-modes.md) ·
[interaction-model](design/interaction-model.md) ·
[feedback-contract](design/feedback-contract.md) ·
[user-journey](design/user-journey.md) ·
[tts](design/tts.md) · [aec](design/aec.md) · [avatar](design/avatar.md) ·
[ui](design/ui.md) · [charge-protection](design/charge-protection.md) ·
[memory-budget](design/memory-budget.md) · [connectivity](design/connectivity.md) ·
[ota](design/ota.md) · [extension-tiers](design/extension-tiers.md)

## 板级（boards/）

[216.md](boards/216.md)（Waveshare ESP32-S3-Touch-AMOLED-2.16） ·
[aidol.md](boards/aidol.md)（PDTECH AIDOL badge，ESP32-P4 + C6）

## 维护约定

- 文档随代码同步：每次上游 sync / 特性合入的 doc commit 刷新对应页。
- 标注 DRAFT 的文档**定稿权在机主**；修订完成 ≠ 评审完成。
- 诚实口径：宿主测试绿 ≠ 上机验证；未上机项一律标「待上机」。
- 根 [`AGENTS.md`](../AGENTS.md) 与 [`CODING_STANDARDS.md`](../CODING_STANDARDS.md)
  是 agent 接手与编码规则入口。