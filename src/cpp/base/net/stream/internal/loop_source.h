// StreamServer / StreamClient 在哪些 loop 上工作：两种来源，一份实现。
//
// - group（原有）：acceptor / connector 与连接都落在 group 的 loop 上，由 group 的线程驱动，停机由 EventLoopGroup::Shutdown 编排。
// - EventLoop（muduo 式）：acceptor / connector 在这个 base loop 上，loop 跑在用户自己的线程里（Run）；
//   可选的 workers（另一个 EventLoopGroup）接收分发过来的新连接，不给就全留在 base 上（muduo 的 setThreadNum(0)）。
//   停机用 EventLoop::Shutdown（loop 内排空）。base 要求 driven_by_caller：连接才有可以跨线程使用的 ConnectionHandle。
//
// 只在 Start / accept 时用，不在收发热路径上。

#pragma once

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/loop/group_access.h"

namespace breeze
{

struct LoopSource
{
    EventLoopGroup* group = nullptr;   // 只给 group
    EventLoop* base = nullptr;         // base 模式
    EventLoopGroup* workers = nullptr; // base 模式下可选

    static LoopSource Of(EventLoopGroup& g) { return {.group = &g}; }
    static LoopSource Of(EventLoop& loop, EventLoopGroup* workers = nullptr)
    {
        if (loop.options().group_id == EventLoopOptions::kNoGroup)
            LOG_FATAL("StreamServer / StreamClient 要求 EventLoopOptions::driven_by_caller（连接才有可以跨线程使用的句柄）");
        return {.base = &loop, .workers = workers};
    }

    // 可以工作：group / workers 已 Start 且没在停机，base 没开始停机。
    bool Running() const noexcept
    {
        if (group != nullptr)
            return group->running();
        return base->accepting() && (workers == nullptr || workers->running());
    }
    // 正在或已经停机：Start 据此区分“还没起来”（编程错误）与“撞上停机”（返回 ESHUTDOWN）。base 模式没有“还没起来”。
    bool Stopping() const noexcept
    {
        if (group != nullptr)
            return group->stopping();
        return !base->accepting() || (workers != nullptr && workers->stopping());
    }
    // acceptor / connector 所在的 loop。
    EventLoop& PickControlLoop() const { return group != nullptr ? GroupAccess::PickLoop(*group) : *base; }
    // 全部 io loop 的个数与第 i 个（rudp 的 reuse_port 每个 loop 一个 socket）：group 的全部 loop；base + workers 时是 workers 的
    // 全部 loop；只有 base 时就是 base。
    std::size_t IoLoopCount() const
    {
        if (group != nullptr)
            return GroupAccess::LoopCount(*group);
        return workers != nullptr ? GroupAccess::LoopCount(*workers) : 1;
    }
    EventLoop& IoLoopAt(std::size_t i) const
    {
        if (group != nullptr)
            return GroupAccess::LoopAt(*group, i);
        return workers != nullptr ? GroupAccess::LoopAt(*workers, i) : *base;
    }
    // 新连接落在哪个 loop。
    EventLoop& PickIoLoop() const
    {
        if (group != nullptr)
            return GroupAccess::PickLoop(*group);
        return workers != nullptr ? GroupAccess::PickLoop(*workers) : *base;
    }
};

} // namespace breeze
