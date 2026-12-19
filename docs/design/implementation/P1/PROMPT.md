# 直接复制给编码 Agent

```text
请接手 MiDisplay 第十二阶段 P1 的编码、补测和返交。项目基线 dev 48eb52a，设计资料 codex/ui-foundation，唯一编码分支 codex/ui-p1。已有初始实现，先审查再补缺口。不要从 dev 重新建空分支。

同一仓库先查 git status -sb 和 git worktree list，保护现有修改。若在另一台机器，使用含基线的克隆，核验 MiDisplay-P1.bundle 后按原名导入两个分支，不覆盖已有分支。确认 codex/ui-foundation 是 HEAD 祖先，记录起始 SHA 为 START。

先读 AGENTS.md、DESIGN.md、docs/design/implementation/AGENT_HANDOFF.md。依次阅读该目录的 ARCHITECTURE.md、DECISIONS.md、PROGRESS.md 和 P1 下 TASK、CONTRACTS、MACOS、WINDOWS、TESTS、REVIEW 文档。对照 docs/design/IMPLEMENTATION_PLAN.md、P1_IMPLEMENTATION.md 及 git diff codex/ui-foundation..HEAD。

按 P1-01 到 P1-10 执行，先复跑，再逐项验证 Q1–Q5。优先补双端一致的失败用例，再做最小修正。保持默认旧入口，复用已有服务和原命令。只允许现有刷新及设置试点，亮度仅用测试接收器。禁止修改业务逻辑、替换现有 UI、改变协议布局或签名发布流程。不进入 P2。

分别执行可用平台的自动化、原生构建与隔离实机测试。缺少 Mac、旧版本或硬件时明确标记未运行，继续其余验证。不要把语法解析当作 Mac 原生构建，不要把模拟握手当作实机兼容证明。

按任务在 codex/ui-p1 本地提交。更新 PROGRESS.md、P1/TESTS.md 和 P1/REVIEW.md。交回 START、被测代码 SHA、最终 HEAD、改动摘要、测试证据、阻塞项、风险和回退步骤。不要推送、合并、删除分支或发布，等待独立审查。
```
