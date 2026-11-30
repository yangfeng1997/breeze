// EventLoop 与平台等待之间的接口：等待、唤醒、事件收集与分发。EventLoop 只经它使用平台能力，
// 不碰 epoll / poll 的系统调用或专有位。实现：EpollBackend（生产默认）、PollBackend（第二个就绪式后端，测试与诊断用）。
//
// Wait 与 Dispatch 分开，让 EventLoop 能在两者之间做自己的事（清 sleeping 标志、取时钟），也让测试能在
// 不依赖内核返回顺序的前提下固定一批事件。

#pragma once

#include <cstdint>

namespace breeze
{

class IFdWatcher;

class IEventBackend
{
public:
    virtual ~IEventBackend() = default;

    // 创建平台资源。返回 errno，失败时已回滚。
    [[nodiscard]] virtual int Init() = 0;

    // 只能在 loop 线程调用。阻塞至多 timeout_ms（-1 = 一直等，0 = 不阻塞），只收集就绪事件，不回调使用方。
    // 返回收集到的事件数；被信号打断或出错返回 0。
    virtual int Wait(int timeout_ms) = 0;

    // 分发最近一次 Wait 收集到的事件，每个事件分发前校验它的事件源仍然有效。
    virtual void Dispatch() = 0;

    // 任意线程可调：让阻塞中（或即将进入）的 Wait 返回。调用方（EventLoop）负责“睡前复查任务队列”的握手，
    // 这里只管把等待叫醒。
    virtual void Wake() noexcept = 0;

    // 就绪式后端返回自身的 IFdWatcher，完成式后端返回空（它们按操作而不是按 fd 注册）。
    virtual IFdWatcher* watcher() noexcept { return nullptr; }
};

} // namespace breeze
