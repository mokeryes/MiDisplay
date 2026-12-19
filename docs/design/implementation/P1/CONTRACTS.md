# 双端行为契约

本表描述预期行为。初始实现的疑点按 [REVIEW](REVIEW.md) 验证。标识仅在本端解析，不要求两台主机出现相同设备字符串。

## 状态和命令

| 字段或动作 | 约束 |
| --- | --- |
| Screen | id、name、online、可缺省的 brightness、sleeping。稳定键分 smart、external、builtin 命名空间。空、重复、已知截断的身份不可定向 |
| Summary | screens、selected、connected、transfers、outputs。后两项为计数，保留各端来源限制。非选中屏缺少读数时保持未知 |
| receive | 只接收本会话且交付序号严格增加的快照。相同内容推进序号但不增加内容版本或重复通知 |
| observe | 同键替换，注销后不再收到下一次通知。回调中更新状态时停止传播已过期版本。回调顺序不作为契约 |
| request / Issue | 请求带 session、sequence、revision、action。分离交付序号与请求序号。序号不持久化 |
| dispatch | 非本会话、未发出、已消费或被更新请求越过的序号返回 stale。合法请求进入处理时即消费，失败也不可重放 |
| refresh | 最多一次调用原刷新方法。accepted 表示交接成功。拒绝为 unavailable，不伪造成功读数 |
| brightness | 仅假接收器。版本必须有效，唯一选中目标在线、未软关屏且有读数。内置 0–100，其他 1–100。版本过期返回 stale，目标或值非法返回 unavailable |
| open / back / forward | 原路由由 page、object、anchor 组成。空栈不可导航。新目标清除前进栈，相同目标不重复入栈。失效屏幕清除对象和锚点，保留分区。失败不提交历史。降级后与当前路由重合也不得卡住后续返回 |

## 路由与策略

以 tests/ui-transition/routes.tsv 为双端样例。数值是包含自身的依赖位集，M0 为最低位。只有启用位和注册处理器都覆盖所需位时才调用新入口。

| 目标 | 所属批次 | 依赖值 | 旧分区 |
| --- | --- | ---: | --- |
| home | M0 | 1 | monitors |
| theme | M0 | 1 | general |
| display | M1 | 3 | monitors |
| layout | M2 | 7 | monitors |
| peer | M3 | 11 | synergy |
| kvm | M4 | 31 | synergy |
| clip、files | M5 | 43 | synergy |
| audio、io | M6 | 75 | audio |
| startup、keys、permissions、updates、logs | M7 | 223 | general |

先检查 MIDISPLAY_LEGACY_UI，非空且不为 0 时禁用。MIDISPLAY_UI_P1 仅接受 1。MIDISPLAY_UI_BATCHES 接受十进制 0–255，非法按 0。MIDISPLAY_UI_THEME 仅在 P1 启用且为 1 时声明候选能力。任何开关均不安装新页面。

## 记录与兼容

键名 MiDisplay.UI.ThemeRecord。参考 tests/ui-transition/record.json。recordVersion 为 1，active 必填，previous 可省略。每个选择包含非空 themeId、version 和 system、light、dark 之一的 appearance。当前 Swift 以 4096 字节、Windows 以 4096 个 UTF-16 单元限长，分别测边界，不假设跨端等长。只读启动不得覆盖未来格式，P1 的 saveConfirmed 只在隔离测试执行。

Windows Ready 请求保留 WPARAM 端点，LPARAM 可为 0 或 Hello 0x4D440100。成功旧回复为 1，新回复以 0x4D410000 为基值，低八位批次，第八位候选。0 延续原握手失败处理，其他未知能力禁用适配。详见 [Windows 接线](WINDOWS.md)。
