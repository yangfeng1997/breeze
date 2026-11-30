// poll(2) 后端：第二个就绪式后端，只用于测试与诊断——每次 Wait 是 O(已登记的 fd 数)，不承诺性能，不作默认。
// 它的价值是证明“换一个就绪式后端不用改驱动与连接”：全部现有网络测试可以在它之上复跑（见 breeze_net_test 的 *_poll 变体）。
// poll 的头与系统调用只出现在 io/poll/。
//
// 与 epoll 的一个语义差别（也是它能抓出的一类缺陷）：epoll 在 fd 关闭时由内核自动摘除，所以拥有者销毁前忘了 Unwatch
// 也“碰巧没事”；poll 不会，登记会一直留着。因此事件源的拥有者必须在关闭 fd / 销毁之前 Unwatch——这本来就是 IFdWatcher 的规则。

#pragma once

#include <poll.h>

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "base/net/io/event_backend_interface.h"
#include "base/net/io/event_source.h"
#include "base/net/io/fd_watcher_interface.h"
#include "base/net/io/ready_event.h"
#include "base/net/socket/unique_fd.h"

namespace breeze
{

class PollBackend final : public IEventBackend, public IFdWatcher
{
public:
    PollBackend() = default;
    ~PollBackend() override = default;

    PollBackend(const PollBackend&) = delete;
    PollBackend& operator=(const PollBackend&) = delete;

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

    // 仅测试用：用手工构造的一批事件替换 Wait 收集到的结果（见 ready_event.h）。
    using ReadyEvent = breeze::ReadyEvent;
    void InjectBatchForTest(const ReadyEvent* batch, std::size_t n);

private:
    void OnWakeEvent(std::uint32_t events) noexcept;
    // 与 pfds_ / sources_ 同下标的条目做“与最后一个交换再弹出”的删除，O(1)。
    void RemoveAt(std::size_t index);

    UniqueFd wakefd_;
    EventSource wake_source_;
    std::vector<pollfd> pfds_;            // 传给 poll 的数组，与 sources_ 同下标
    std::vector<EventSource*> sources_;
    std::unordered_map<int, std::size_t> index_; // fd → 下标
    std::vector<ReadyEvent> ready_;       // 最近一次 Wait 收集到的结果；回调里增删登记不影响它
};

} // namespace breeze
