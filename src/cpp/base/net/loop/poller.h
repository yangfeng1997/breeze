// EventLoop 与平台等待之间的接口：等待、唤醒、事件分发，以及 fd 的登记。对应 muduo 的 Poller。
// EventLoop 只经它使用平台能力，不碰 epoll / poll 的系统调用或专有位。实现：EpollPoller（默认）、PollPoller（测试与诊断，
// 全部网络测试可以在它之上复跑，见 breeze_net_test 的 *_poll 变体）。设计见 docs/网络库设计.md §13。
//
// Wait 与 Dispatch 分开，让 EventLoop 能在两者之间做自己的事（清 sleeping 标志、取时钟），也让测试能在
// 不依赖内核返回顺序的前提下固定一批事件。
//
// 事件位统一用 <poll.h> 的 POLLIN / POLLOUT / POLLERR / POLLHUP / POLLRDHUP。Linux 上它们与 EPOLL* 同值，
// EpollPoller 用 static_assert 钉住并原样透传；调用方只写 POLL*，EPOLL* 只出现在 epoll_poller.*。保持水平触发。
//
// 登记的生命周期规则（审计结论见 docs/网络库设计.md §13.2）：
// - Channel 归拥有者，注销前不能销毁；Unwatch 之后对象仍可留到本轮 Dispatch 结束再销毁。
// - 同一个 fd 换拥有者、或交接给新的 Channel，必须先 Unwatch 再 Watch。
// - 回调里可以 Unwatch 任何 Channel（包括自己），也可以销毁自己（Dispatch 回调返回后不再访问它）；
//   但不能销毁同一批里还没分发的别的 Channel——那些要延后到 Dispatch 结束之后（任务阶段 / 回收阶段）。
// 调用方一律经 EventLoop::Watch / Modify / Unwatch（Debug 下断言在 loop 线程），不要直接拿 Poller。

#pragma once

#include <poll.h>

#include <cstddef>
#include <cstdint>
#include <memory>

#include "base/net/loop/channel.h"

namespace breeze
{

class Poller
{
public:
    enum class Kind : std::uint8_t
    {
        Default, // 取 DefaultKind()
        Epoll,   // 生产默认
        Poll,    // 测试与诊断：不承诺性能
    };

    // 仅测试用：手工构造的一条"就绪事件"。InjectBatchForTest 用一批它替换 Wait 收集到的结果，
    // 让测试不依赖内核返回事件的顺序；之后调 Dispatch 即按给定顺序分发。
    struct ReadyEvent
    {
        Channel* channel;
        std::uint32_t events;
    };

    virtual ~Poller() = default;

    // 创建平台资源。返回 errno，失败时已回滚。
    [[nodiscard]] virtual int Init() = 0;

    // 只能在 loop 线程调用。阻塞至多 timeout_ms（-1 = 一直等，0 = 不阻塞），只收集就绪事件，不回调使用方。
    // 返回收集到的事件数；被信号打断或出错返回 0。
    virtual int Wait(int timeout_ms) = 0;

    // 分发最近一次 Wait 收集到的事件，每个事件分发前校验它的 Channel 仍然有效。
    virtual void Dispatch() = 0;

    // 任意线程可调：让阻塞中（或即将进入）的 Wait 返回。调用方（EventLoop）负责"睡前复查任务队列"的握手，
    // 这里只管把等待叫醒。
    virtual void Wake() noexcept = 0;

    // 登记 fd 关注的事件。返回 errno：新 fd 登记失败是可恢复的资源耗尽（ENOSPC / ENOMEM），调用方只关这一条连接。
    // 成功后 ch 才生效（armed）。
    [[nodiscard]] virtual int Watch(int fd, std::uint32_t events, Channel& ch) = 0;

    // 修改已登记 fd 的关注事件，ch 保持不变。已登记的 fd 改不动是不可恢复的，LOG_FATAL。
    virtual void Modify(int fd, std::uint32_t events, Channel& ch) = 0;

    // 注销：先让 ch 失效，再删内核里的登记；之后本轮同一批里残留的该 Channel 的事件不再分发。失败同样 LOG_FATAL。
    virtual void Unwatch(int fd, Channel& ch) = 0;

    // ---- 装配 ----

    // 创建（尚未 Init）。Default 解析成 DefaultKind()。
    static std::unique_ptr<Poller> Create(Kind kind = Kind::Default);

    // 进程级默认：生产恒为 Epoll；只有测试可以经 SetDefaultKindForTest 改它，让所有以默认选项创建的
    // EventLoop（含 EventLoopGroup 里的）都用它。由测试公共件在 main 之前按环境变量 BREEZE_NET_TEST_POLLER 调用
    // （见 testing/test_poller_env.cpp）；生产路径不读环境变量。
    static Kind DefaultKind() noexcept;
    static void SetDefaultKindForTest(Kind kind) noexcept;
};

} // namespace breeze
