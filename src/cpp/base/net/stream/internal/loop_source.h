// 服务端 / 客户端 / Agent / shm / rudp 在哪些 loop 上工作：muduo 的 baseLoop 加可选的线程池。
//
// - base：acceptor / connector / 控制面在这个 loop 上。loop 跑在用户自己的线程里（Run），或是 EventLoopGroup 的一个 loop；
//   要求连接有可以跨线程使用的 ConnectionHandle（driven_by_caller，或 group 里的 loop），否则 LOG_FATAL。
// - workers（可选，另一个 EventLoopGroup）：接收分发过来的新连接，不给就全留在 base 上（muduo 的 setThreadNum(0)）。
//   base 也可以是 workers 里的一个 loop：这就是"N 个 loop 平等，accept 在其中一个上"。
// 停机用 EventLoop::Shutdown（loop 内排空）或所属 group 的 Shutdown。
//
// 只在 Start / accept 时用，不在收发热路径上。

#pragma once

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"

namespace breeze
{

struct LoopSource
{
    EventLoop* base = nullptr;
    EventLoopGroup* workers = nullptr; // 可选

    static LoopSource Of(EventLoop& loop, EventLoopGroup* workers = nullptr)
    {
        if (loop.options().group_id == EventLoopOptions::kNoGroup)
            LOG_FATAL("服务端 / 客户端要求 EventLoopOptions::driven_by_caller（连接才有可以跨线程使用的句柄）");
        return {.base = &loop, .workers = workers};
    }

    // 可以工作：base 没开始停机，workers（给了的话）已 Start 且没在停机。
    bool Running() const noexcept { return base->accepting() && (workers == nullptr || workers->running()); }
    // 正在或已经停机：Start 据此区分“workers 还没 Start”（编程错误）与“撞上停机”（返回 ESHUTDOWN）。
    bool Stopping() const noexcept { return !base->accepting() || (workers != nullptr && workers->stopping()); }
    // acceptor / connector 所在的 loop。
    EventLoop& ControlLoop() const { return *base; }
    // 全部 io loop 的个数与第 i 个（rudp 的 reuse_port 每个 loop 一个 socket）：有 workers 是 workers 的全部 loop，否则只有 base。
    std::size_t IoLoopCount() const { return workers != nullptr ? workers->size() : 1; }
    EventLoop& IoLoopAt(std::size_t i) const { return workers != nullptr ? workers->LoopAt(i) : *base; }
    // 新连接落在哪个 loop：workers 里连接数最少的，没有 workers 就是 base。
    EventLoop& PickIoLoop() const { return workers != nullptr ? workers->PickLoop() : *base; }
};

} // namespace breeze
