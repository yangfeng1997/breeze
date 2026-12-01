// UDS 服务端：监听一个 UdsEndpoint（路径或抽象名）。与 TcpServer 并列，各自实现 INetServer，内部组合同一个 StreamListener
// （accept / 过滤 / 分配 loop / 停机的逻辑只写了一份）；UDS 的选项里没有 TCP 专有的 keepalive 等，
// AcceptFilter 看到的 PeerInfo 带 credentials（uid / gid / pid）。
// 生命周期、Start / Stop 的约定见 stream/internal/stream_listener.h。

#pragma once

#include <sys/socket.h>

#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_server_interface.h"
#include "base/net/stream/internal/stream_listener.h"
#include "base/net/uds/uds_endpoint.h"

namespace breeze
{

struct UdsServerOptions
{
    ConnectionOptions connection; // 水位、idle_timeout：对每条被接受的连接生效
    AcceptFilter accept_filter;   // 空 = 全部接受；PeerInfo::credentials 是对端进程的 uid / gid / pid，可据此校验身份
    int backlog = SOMAXCONN;      // 内核还会按 net.core.somaxconn 截断
};

class UdsServer final : public INetServer
{
public:
    // acceptor 在 base loop 上；workers 非空时新连接分发过去，空则连接也留在 base 上（见 StreamListener）。
    UdsServer(EventLoop& base,
              const UdsEndpoint& endpoint,
              UdsServerOptions options,
              IConnectionHandler& handler,
              FrameCodecFactory factory,
              EventLoopGroup* workers = nullptr);

    [[nodiscard]] int Start() override { return listener_.Start(); }
    void Stop() override { listener_.Stop(); }
    const Endpoint& endpoint() const noexcept override { return listener_.endpoint(); }

    // 实际绑定的地址（与构造时给的相同）。
    UdsEndpoint local_endpoint() const;

private:
    StreamListener listener_;
};

} // namespace breeze
