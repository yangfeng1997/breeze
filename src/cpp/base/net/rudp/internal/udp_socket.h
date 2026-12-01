// 注册在 EventLoop 上的 UDP socket：批量收（recvmmsg）、分片发（sendmsg，两个 iovec 不拷贝）。
// 服务端一个 socket 服务所有会话（不 connect，按来源地址分发）；
// 客户端的 socket connect 到服务端（内核只放行该来源的包）。
// 设计见 docs/网络库设计.md §4.14。
//
// 只能在所属 EventLoop 的线程上使用。UDP 不可靠，发送失败（缓冲满 EAGAIN / ENOBUFS）就丢：KCP 会重传。
// 析构只关 fd（epoll 会自动摘掉）而不碰 loop：loop 可能已经先销毁了；要在 loop 还活着时摘掉并关掉，调 Close()。

#pragma once

#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "base/net/endpoint/endpoint.h"
#include "base/net/loop/channel.h"
#include "base/net/loop/event_loop.h"
#include "base/net/rudp/rudp_options.h"
#include "base/net/socket/unique_fd.h"

namespace breeze
{

class IDatagramHandler
{
public:
    // 收到一个数据报。data 只在回调内有效。回调里不能销毁 socket。
    virtual void OnDatagram(const sockaddr_storage& src, socklen_t src_len, std::span<const std::byte> data) = 0;
    // 内核报告的 socket 错误（POLLERR 里的 SO_ERROR，或 recv 的 ECONNREFUSED 这类 ICMP 错误），已清除，socket 仍可用。
    virtual void OnSocketError(int /*sys_errno*/) {}

protected:
    ~IDatagramHandler() = default;
};

class UdpSocket final
{
public:
    // 服务端：bind 到 local 并登记进 loop（loop 线程上一步到位）。成功时 out 有值，失败返回 errno（out 不变）。
    [[nodiscard]] static int OpenServer(EventLoop& loop,
                                        const Endpoint& local,
                                        const RUdpOptions& options,
                                        IDatagramHandler& handler,
                                        std::unique_ptr<UdpSocket>& out,
                                        bool reuse_port = false);
    // 客户端：connect 到 peer（UDP 的 connect 只设默认对端，立即返回）。
    [[nodiscard]] static int OpenClient(EventLoop& loop,
                                        const Endpoint& peer,
                                        const RUdpOptions& options,
                                        IDatagramHandler& handler,
                                        std::unique_ptr<UdpSocket>& out);

    // 只 bind、不登记：任意线程可调，失败的 errno 直接返回；成功后收到的数据报在内核缓冲里排着，Attach 之后才被读。
    // RUdpServer::Start 在调用线程里 bind，再把 Attach 投给 loop，调用方不用等 loop。
    [[nodiscard]] static int PrepareServer(EventLoop& loop,
                                           const Endpoint& local,
                                           const RUdpOptions& options,
                                           IDatagramHandler& handler,
                                           std::unique_ptr<UdpSocket>& out,
                                           bool reuse_port = false);

    ~UdpSocket() = default;

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    // 发一个数据报：prefix 与 payload 拼成一个包（任一可以为空）。to 为空 = 用 connect 的对端。
    // 返回 0 或 errno；EAGAIN / ENOBUFS 也是错误码，调用方按丢包处理，不要重试。
    int Send(std::span<const std::byte> prefix,
             std::span<const std::byte> payload,
             const sockaddr_storage* to,
             socklen_t to_len) noexcept;

    // 实际绑定的本地地址（端口填 0 时是系统分配的）。
    const Endpoint& local() const noexcept { return local_; }
    int fd() const noexcept { return fd_.get(); }
    bool open() const noexcept { return fd_.valid(); }

    // loop 线程：把 fd 登记进 loop。返回 errno（登记失败是可恢复的资源耗尽），失败时 fd 仍开着，由 Close 收尾。
    [[nodiscard]] int Attach();
    // 摘出 epoll 并关闭 fd。幂等；只 Prepare 过、没 Attach 的任何线程都可以关。
    void Close();

private:
    UdpSocket(EventLoop& loop, UniqueFd fd, Endpoint local, IDatagramHandler& handler)
        : loop_(loop)
        , channel_(Channel::Of<UdpSocket, &UdpSocket::OnEvents>(this))
        , fd_(std::move(fd))
        , handler_(handler)
        , local_(std::move(local))
    {
    }

    static int Open(EventLoop& loop,
                    const Endpoint& ep,
                    bool server,
                    bool attach,
                    const RUdpOptions& options,
                    IDatagramHandler& handler,
                    std::unique_ptr<UdpSocket>& out,
                    bool reuse_port = false);

    void OnEvents(std::uint32_t events);
    // 读一批，返回收到的数据报个数；0 = 没有更多。
    int ReadBatch();

    EventLoop& loop_;
    Channel channel_;
    UniqueFd fd_;
    IDatagramHandler& handler_;
    Endpoint local_;
    bool registered_ = false;
};

} // namespace breeze
