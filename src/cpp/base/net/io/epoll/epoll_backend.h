// epoll 后端：生产默认的就绪式后端。同时实现 IEventBackend（等待 / 唤醒 / 分发）与 IFdWatcher（fd 注册）。
// 事件位直接透传（POLL* 与 EPOLL* 同值，见 epoll_backend.cpp 的 static_assert）。epoll 的头与系统调用只出现在 io/epoll/。
// 对象不可移动：epoll 里保存着 wake_source_ 的地址。

#pragma once

#include <sys/epoll.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "base/net/io/event_backend_interface.h"
#include "base/net/io/event_source.h"
#include "base/net/io/fd_watcher_interface.h"
#include "base/net/socket/unique_fd.h"

namespace breeze
{

class EpollBackend final : public IEventBackend, public IFdWatcher
{
public:
    EpollBackend() = default;
    ~EpollBackend() override = default;

    EpollBackend(const EpollBackend&) = delete;
    EpollBackend& operator=(const EpollBackend&) = delete;

    // ---- IEventBackend ----
    [[nodiscard]] int Init() override;
    int Wait(int timeout_ms) override;
    void Dispatch() override;
    void Wake() noexcept override;
    IFdWatcher* watcher() noexcept override { return this; }

    // ---- IFdWatcher ----
    [[nodiscard]] int Watch(int fd, std::uint32_t events, EventSource& src) override;
    void Modify(int fd, std::uint32_t events, EventSource& src) override;
    void Unwatch(int fd, EventSource& src) override;

    // 仅测试用：用手工构造的一批事件替换 Wait 收集到的结果，让测试不依赖内核的返回顺序；之后调 Dispatch 即按给定顺序分发。
    struct ReadyEvent
    {
        EventSource* source;
        std::uint32_t events;
    };
    void InjectBatchForTest(const ReadyEvent* batch, std::size_t n);

private:
    void OnWakeEvent(std::uint32_t events) noexcept;

    static constexpr int kMaxEvents = 1024;

    UniqueFd epfd_;
    UniqueFd wakefd_;
    EventSource wake_source_;
    std::array<epoll_event, kMaxEvents> events_;
    int count_ = 0;
};

} // namespace breeze
