// TCP 服务端：监听一个 TcpEndpoint。与 UdsServer 并列，各自实现 INetServer，内部组合同一个 StreamListener
// （accept / 过滤 / 分配 loop / 停机的逻辑只写了一份，见 stream/internal/stream_listener.h）。
// 区别只在类型化的端点与选项：TCP 专有的 keepalive、TLS 放在 TcpServerOptions，UDS 的选项里没有它们。
// 生命周期、Start / Stop 的约定见 stream/internal/stream_listener.h。

#pragma once

#include <sys/socket.h>

#include <memory>

#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_server_interface.h"
#include "base/net/stream/internal/stream_listener.h"
#include "base/net/stream/stream_layer_interface.h"
#include "base/net/tcp/tcp_endpoint.h"
#include "base/net/tcp/tcp_options.h"

namespace breeze
{

struct TcpServerOptions
{
    ConnectionOptions connection; // 水位、idle_timeout、handshake_timeout：对每条被接受的连接生效
    TcpOptions tcp;               // keepalive、TCP_USER_TIMEOUT
    // 字节流层（TLS）：空 = 明文。与 codec 互相独立（`tls` = 层 + LengthPrefix，`wss` = 层 + WebSocket）。
    // 工厂被所有 loop 的线程并发用，须线程安全。
    std::shared_ptr<const IStreamLayerFactory> tls;
    AcceptFilter accept_filter;   // 空 = 全部接受；PeerInfo::endpoint 是对端的 IP 与端口，没有 credentials
    int backlog = SOMAXCONN;      // 内核还会按 net.core.somaxconn 截断
};

class TcpServer final : public INetServer
{
public:
    // acceptor 在 base loop 上；workers 非空时新连接分发过去，空则连接也留在 base 上（见 StreamListener）。
    TcpServer(EventLoop& base,
              const TcpEndpoint& endpoint,
              TcpServerOptions options,
              IConnectionHandler& handler,
              FrameCodecFactory factory,
              EventLoopGroup* workers = nullptr);

    [[nodiscard]] int Start() override { return listener_.Start(); }
    void Stop() override { listener_.Stop(); }
    const Endpoint& endpoint() const noexcept override { return listener_.endpoint(); }

    // 实际绑定的地址：端口填 0 时，Start 成功之后这里是系统分配的端口。Start 之前就是构造时给的端点。
    TcpEndpoint local_endpoint() const;

private:
    StreamListener listener_;
};

} // namespace breeze
