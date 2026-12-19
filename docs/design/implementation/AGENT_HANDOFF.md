# MiDisplay 原生 UI · 编码 Agent 入口

本轮只交接 P1。先读 [项目规则](../../../AGENTS.md)、[视觉底线](../../../DESIGN.md)、[实施计划第 3 节](../IMPLEMENTATION_PLAN.md#steps) 和 [初始实现记录](../P1_IMPLEMENTATION.md)。再读 [架构](ARCHITECTURE.md)、[决策](DECISIONS.md) 和 [任务表](P1/TASK.md)。已有代码是待审查的起点，先复现再决定改动。

## 取得工作副本

| 引用 | 用途 |
| --- | --- |
| dev 的 48eb52aef1d2fc78e5054d19428184b73d979ba6 | 本轮冻结基线，原 UI 对照 |
| codex/ui-foundation | 设计、原型和交接资料。此分支没有 P1 源文件和测试样例 |
| codex/ui-p1 | 前一分支的直接后继，包含初始实现、双端测试和共享样例。后续只在这里编码 |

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

## 开发与返交

1. 将检出的初始 HEAD 记作 START。对照 [P1 合同](P1/CONTRACTS.md) 与 [审查条目](P1/REVIEW.md) 复跑现状，优先验证历史导航、监听回调和旧协议。
2. 按 [macOS](P1/MACOS.md) 与 [Windows](P1/WINDOWS.md) 分工执行。每个可复现偏差先补测试，再做最小修改。现有实现满足条件时直接记录证据。
3. 按 [测试清单](P1/TESTS.md) 验收。每批使用独立提交，记录任务号。更新 [进度](PROGRESS.md) 和审查表，保留未运行项。返交 START、代码 HEAD、测试环境、结果、风险、待确认事项和 git diff --stat START..HEAD 的实际输出。
4. 设计 Agent 复核，用户确认实机体验后再决定合入 dev。合入 P1 已包含基础提交，无须重复拣选。后续阶段从届时最新 dev 开始。此轮不推送、不合并、不删除分支、不发布。

可直接复制 [编码提示词](P1/PROMPT.md)。
