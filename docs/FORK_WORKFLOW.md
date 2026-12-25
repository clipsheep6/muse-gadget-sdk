# Fork 工作流（FORK_WORKFLOW）

> **EN summary.** `main` is a pure mirror of upstream `meta/muse-gadget-sdk`
> (never pushable, never carries product code). `muse-product` is a linear
> patch series on top, rebased at each sync. Push only to your own fork
> remote (`--force-with-lease` on the product branch only, never on `main`).
> Sync cadence: a read-only upstream rescan every two weeks; an actual rebase
> only when a merged upstream PR touches a seam file or a needed fix lands.
> Every sync: dated backup branch → triage → drop already-merged adoptions by
> patch-id → rebase → rebuild both boards + four gates + full host tests →
> human-approved on-device smoke → refresh docs. Apache-2.0: keep upstream
> LICENSE/NOTICE, state modifications, keep upstream copyright on derived
> files and add the fork line.

## 1. 分支与 remote 模型

- `origin` = 上游 `meta/muse-gadget-sdk`（原 facebookincubator，GitHub 重定向）。
  **永不可推**：`git remote set-url --push origin DISABLED` 硬化。
- `fork` = 自己的公开 fork（如 `github.com/<you>/muse-gadget-sdk`）。push 只去这里。
- `main`：纯上游镜像，ff-only；fork 的 main 同样保持镜像（便于 GitHub
  「Sync fork」与向上游提 PR），建议在 GitHub 开分支保护。
- `muse-product`：产品主干，**线性 patch 序列**（topic 回主干用 rebase /
  fast-forward，不用 merge commit）。每次 sync rebase 到新 main。
- 每次 sync / 历史改写前打**日期备份分支**；备份分支永不改写、永不删除（除非机主批准）。
- force-push 仅限自己 fork 的产品分支且 `--force-with-lease`；绝不 main/上游。

## 2. 上游同步流水线（触发才做）

1. `git fetch origin`，看 `main..origin/main` 增量。
2. **分诊**：哪些 merged PR 碰本 fork 的 seam 文件（`muse_voice.c` /
   chat_session / Kconfig / CMake / glue）或带来需要的修复。
3. **丢弃已合并的采纳 commit**：`git cherry` / patch-id 比对；凡标
   `muse: adopt upstream #N` 的 commit，上游合并后整笔 drop。
4. `git rebase origin/main muse-product`，重解 core-seam 冲突。
5. **门**：双板构建（含 localtest 变体）+ 四门禁 + host 全测试 → 人批准上机
   smoke。未过门不宣称同步完成。
6. 刷新尺寸基线（[design/memory-budget.md](design/memory-budget.md)）与文档
   （doc commit 随 sync 一起落）。

节奏：**每 2 周一次只读 rescan**（便宜、无副作用）；sync rebase 只在 seam 被碰
或需要某修复时触发。每月核对备份与冲突面。

## 3. 冲突最小化规则（与 CODING_STANDARDS 同源）

- seam 保持 ≤~30 行、单独成 commit；产品逻辑**优先新文件 + hook**，不织入共享文件。
- 注册块追加到 Kconfig/CMake 末尾；板级移植只新增板文件 + overlay，不新增 seam。
- 采纳上游的 commit 统一标 `muse: adopt upstream #N`，sync 时机械丢弃。
- **可上游化候选**（每上游化一笔，rebase 面永久缩一圈）：resend 400 重试修复
  （上游 issue #557）、boot DMA 探针 helper、DIRAM 预算门工具、PCF85063 RTC
  板级钩子、逐句 TTS（骑上游 provider seam）、capture/avatar gate seam、
  tap-to-interrupt（上游 PR #900，合并后对齐丢弃）。

## 4. 历史改写铁律（如需 squash/线性化）

1. 先打日期备份分支并核对 `git diff` 为空。
2. 在**试用分支**上改写；`git diff <备份>..<试用>` 必须**逐字节为空**。
3. 双板构建绿 + 四门禁 PASS + host 全绿。
4. **机主批准**后才 swap 产品分支；swap 后可 reset 回备份（须批准）。
5. 提交信息自包含（不引内部任务号/本机路径）；作者署名统一。

## 5. License / 署名（Apache-2.0）

- 保留上游 LICENSE/NOTICE 义务；本 fork 是衍生作品：README 或本页声明
  「基于 meta/muse-gadget-sdk 的本地定制，非官方、与 Meta 无隶属关系；
  『Muse』为 Meta 服务名」。
- 衍生文件保留上游版权声明并追加 fork 行；**纯原创新文件**用 fork 作者版权行
  （`Copyright (c) 2026 butter`）+ Apache-2.0。第三方 MIT/OFL 素材按
  `esp32/devices/licenses/` 与字体 LICENSE 文件归属。
- `esp32/dev_signing_key.pem` 是**上游公开 dev 密钥**；发布产品前必须换私有
  签名密钥（SECURE_BOOT 未烧录，见 [design/ota.md](design/ota.md)）。

## 6. 入仓卫生（公开 fork）

- 入仓内容默认全网可见：产品取向/商用竞品分析/内部评审/非公开硬件来源细节
  一律不入仓；文档策展规则见 [README.md](README.md) 维护约定。
- push 前最后一道：人工过入仓文件清单 + 密钥模式扫描（token/私钥/凭据/
  真实 SSID）；确认无构建产物、flash 备份、厂商 dump 混入。
- 真实 SDK token、Wi-Fi 凭据、私有签名钥永不入仓（token 机制见
  [ENV_SETUP.md](ENV_SETUP.md) §4）。