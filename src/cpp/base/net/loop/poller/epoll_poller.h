// epoll 实现：生产默认的 Poller。
// 事件位直接透传（POLL* 与 EPOLL* 同值，见 epoll_poller.cpp 的 static_assert）。epoll 的头与系统调用只出现在 loop/poller/epoll_poller.*。
// 对象不可移动：epoll 里保存着 wake_channel_ 的地址。

#pragma once

#include <sys/epoll.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "base/net/loop/poller.h"
#include "base/net/loop/channel.h"
#include "base/net/socket/unique_fd.h"

namespace breeze
{

class EpollPoller final : public Poller
{
public:
    EpollPoller() = default;
    ~EpollPoller() override = default;

    EpollPoller(const EpollPoller&) = delete;
    EpollPoller& operator=(const EpollPoller&) = delete;

    // ---- 等待 / 分发 ----
    [[nodiscard]] int Init() override;
    int Wait(int timeout_ms) override;
    void Dispatch() override;
    void Wake() noexcept override;

    // ---- 登记 ----
    [[nodiscard]] int Watch(int fd, std::uint32_t events, Channel& src) override;
    void Modify(int fd, std::uint32_t events, Channel& src) override;
    void Unwatch(int fd, Channel& src) override;

    // 仅测试用：用手工构造的一批事件替换 Wait 收集到的结果（见 Poller::ReadyEvent）。
    void InjectBatchForTest(const Poller::ReadyEvent* batch, std::size_t n);

private:
    void OnWakeEvent(std::uint32_t events) noexcept;

    static constexpr int kMaxEvents = 1024;

    UniqueFd epfd_;
    UniqueFd wakefd_;
    Channel wake_channel_;
    std::array<epoll_event, kMaxEvents> events_;
    int count_ = 0;
};

} // namespace breeze
