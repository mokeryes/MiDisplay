#pragma once

// 未处理异常诊断：把异常代码、故障线程、故障模块和调用栈写入 app.log，
// 并在本地生成 minidump，便于反馈问题时定位崩溃点。
namespace Crash
{
    void Install();
    // 注册零分配、零锁的进程崩溃紧急清理钩子（仅由托盘主进程注册，用于在崩溃第一时间还原软断开的显示拓扑）
    void SetEmergencyCleanup(void (*fn)() noexcept) noexcept;
}
