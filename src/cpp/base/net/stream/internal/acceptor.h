// 监听一个 endpoint，接受连接并交给回调。设计见 docs/网络库设计.md §4.8 / §4.11。
//
// Prepare（socket / bind / listen）可以在任何线程做，失败的 errno 直接返回；Attach / Stop 登记与注销 fd，只能在所属
// EventLoop 的线程上做（loop 未运行、已停止时不限）。StreamListener 就是调用线程 Prepare、再把 Attach 投给 loop。

#pragma once

#include <sys/socket.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>

#include "base/net/endpoint/endpoint.h"
#include "base/net/loop/channel.h"
#include "base/net/loop/event_loop.h"
#include "base/net/socket/unique_fd.h"

namespace breeze
{

class Acceptor final
{
public:
    // 每接受一条连接调用一次；peer 为空表示对端未命名（UDS 客户端通常如此）。
    using OnAccept = std::move_only_function<void(UniqueFd, std::optional<Endpoint>)>;

    Acceptor(EventLoop& loop, Endpoint endpoint, OnAccept on_accept);
    ~Acceptor();

    Acceptor(const Acceptor&) = delete;
    Acceptor& operator=(const Acceptor&) = delete;

    // 任意线程：创建 socket、bind、listen。返回 errno（0 = 成功），失败时已回滚（不残留 fd）。成功后 endpoint() 就是实际地址。
    // UDS 路径会先探测残留文件（见 sock::Bind）。此时还没有登记到 loop，连接在内核的 backlog 里排着，Attach 之后才被接受。
    [[nodiscard]] int Prepare(int backlog = SOMAXCONN);
    // loop 线程：把监听 fd 登记到 loop。返回 errno（登记失败是可恢复的资源耗尽），失败时监听 fd 仍开着，由 Stop 收尾。
    [[nodiscard]] int Attach();
    // Prepare + Attach：loop 线程上一步到位（测试用；StreamListener 自己拆开做，Prepare 在调用线程里）。
    [[nodiscard]] int Listen(int backlog = SOMAXCONN);
    // 停止接受并关闭监听 fd；UDS 路径随之 unlink（是本对象 bind 出来的）。重复调用是空操作。
    // 已经 Attach 的要在 loop 线程上做（要 Unwatch）；只 Prepare 过的任何线程都行。
    void Stop();

    // 实际绑定的地址：端口填 0 时这里是系统分配的端口。
    const Endpoint& endpoint() const noexcept { return endpoint_; }

    // 因 fd 耗尽（EMFILE / ENFILE）而被接受后立即关闭的连接数。
    // 可在任意线程读（测试用）。
    std::uint64_t rejected_fd_exhausted() const noexcept
    {
        return rejected_fd_exhausted_.load(std::memory_order_relaxed);
    }

private:
    void OnEvents(std::uint32_t events);
    void HandleFdExhausted();

    // 每次就绪最多接受这么多条：水平触发下剩下的会再次就绪，不让一次涌入的连接独占 loop。
    static constexpr int kMaxAcceptPerEvent = 64;

    EventLoop& loop_;
    Channel channel_; // 监听 fd 的事件源；Listen 时 Watch，Stop 时 Unwatch
    Endpoint endpoint_;
    OnAccept on_accept_;
    UniqueFd listen_fd_;
    UniqueFd idle_fd_; // 预留的空闲 fd（/dev/null）：fd 耗尽时腾出一个名额，把待接受的连接接出来关掉
    bool watching_ = false; // 已经登记到 loop（Attach 成功）
    std::atomic<std::uint64_t> rejected_fd_exhausted_{0};
    EventLoop::Clock::time_point last_exhausted_log_{};
};

} // namespace breeze
