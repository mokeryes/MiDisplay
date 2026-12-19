# MiDisplay 原生 UI · 所有权交接与实施入口

> **所有权交接声明（现行有效）**
> 用户已正式授权当前主责团队全面独立承接 MiDisplay macOS + Windows 双端原生 UI 重构（P1–P7 全生命周期）。
> - **原「等待原设计 Agent 审查、返交原设计 Agent」及「不推送」条款已正式取消。**
> - 本阶段（P1）收口后将推送至 `origin/codex/ui-p1` 进入**待用户验收态**；本轮**不合入 `dev`/`main`、不发版**，经用户验收确认后再启动 P2。
> - 下文原有基线哈希与接手步骤作为交接背景保留，供追溯与复核使用。

以下背景入口对应 P1 初始移交。先读 [项目规则](../../../AGENTS.md)、[视觉底线](../../../DESIGN.md)、[实施计划第 3 节](../IMPLEMENTATION_PLAN.md#steps) 和 [初始实现记录](../P1_IMPLEMENTATION.md)。再读 [架构](ARCHITECTURE.md)、[决策](DECISIONS.md) 和 [任务表](P1/TASK.md)。已有代码是待审查的起点，先复现再决定改动。

## 取得工作副本

| 引用 | 用途 |
| --- | --- |
| dev 的 48eb52aef1d2fc78e5054d19428184b73d979ba6 | 本轮冻结基线，原 UI 对照 |
| codex/ui-foundation（`98f8a55`） | 设计、原型和交接资料。此分支没有 P1 源文件和测试样例 |
| codex/ui-p1（初始 `START` = `3450108`，当前代码 HEAD = `a9d56e3`） | 前一分支的直接后继，包含初始实现、本轮修复（`ba5640d`、`c32db9b`）、双端测试和共享样例 |

同一仓库先检查 git status 和 git worktree list。若本目录已经检出 P1，直接使用。其他工作树占用 P1 时转到该工作树。保护本地修改，不强制切换、不清理未跟踪文件。

```sh
git status -sb
git switch codex/ui-p1
git merge-base --is-ancestor 48eb52a codex/ui-foundation
git merge-base --is-ancestor codex/ui-foundation HEAD
git diff --stat 48eb52a..codex/ui-foundation
git diff --name-status codex/ui-foundation..HEAD
git rev-parse HEAD
```

在另一台机器使用移交包时，先在含完整基线提交、没有同名本地分支的克隆中执行以下命令，再执行上面的检查。把文件放到仓库外的上一级目录。增量包仅包含交接时的两次提交，不含编译产物。若同名分支已存在，先比较 SHA，勿覆盖已有进度。

```sh
git cat-file -t 48eb52aef1d2fc78e5054d19428184b73d979ba6
git bundle verify ../MiDisplay-P1.bundle
git bundle list-heads ../MiDisplay-P1.bundle
git fetch ../MiDisplay-P1.bundle refs/heads/codex/ui-foundation:refs/heads/codex/ui-foundation refs/heads/codex/ui-p1:refs/heads/codex/ui-p1
```

## 开发与交付流程（现行口径）

1. 本轮起点 `START` = `3450108`，代码修复已合入 `codex/ui-p1`（HEAD = `a9d56e3`，含 `ba5640d` 与 `c32db9b`；`git diff --stat 3450108..a9d56e3`：7 files changed, 1159 insertions(+), 136 deletions(-)）。对照 [P1 合同](P1/CONTRACTS.md) 与 [审查条目](P1/REVIEW.md) 完成了 Q1–Q5、N2、N4 修复及 L4 独立异构审校（`APPROVE`）。
2. 按 [macOS](P1/MACOS.md) 与 [Windows](P1/WINDOWS.md) 维护双端契约测试与实机验证记录，保留未运行项，严禁虚报通过。
3. 按 [测试清单](P1/TESTS.md) 与 [进度](PROGRESS.md) 记录已通过的 macOS 构建/自动化证据、Windows 纯头文件辅助复核边界以及待补测的 Windows/Mac 实机项。
4. 历史条款「交回设计 Agent 复核、不推送」已随用户授权取消；现行交付方式为：文档收口提交后推送至 `origin/codex/ui-p1` 进入**待用户验收态**，不合入 `dev`/`main`、不发布。经用户验收确认（并完成必要实机补测）后再决定合入 `dev` 及启动 P2。

原移交提示词归档见 [编码提示词](P1/PROMPT.md)（仅作背景参考）。
