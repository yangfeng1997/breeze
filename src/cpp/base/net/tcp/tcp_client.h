// TCP 客户端：连接一个 TcpEndpoint 并自动重连。与 UdsClient 并列，各自实现 INetClient，内部组合同一个 StreamDialer
// （重连 / 超时 / 状态逻辑只写了一份，见 stream/internal/stream_dialer.h）；
// 区别只在类型化的端点与选项：TCP 专有的 keepalive、TLS 放在 TcpClientOptions，UDS 的选项里没有它们。
// 生命周期、Start / Stop / Send 的约定见 stream/internal/stream_dialer.h。

#pragma once

#include <chrono>
#include <memory>

#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_client_interface.h"
#include "base/net/stream/internal/stream_dialer.h"
#include "base/net/stream/stream_layer_interface.h"
#include "base/net/tcp/tcp_endpoint.h"
#include "base/net/tcp/tcp_options.h"

namespace breeze
{

struct TcpClientOptions
{
    ConnectionOptions connection; // 水位、idle_timeout、handshake_timeout
    TcpOptions tcp;               // keepalive、TCP_USER_TIMEOUT
    // 字节流层（TLS）：空 = 明文。握手失败按连接失败处理：退避重试并触发 on_connect_failed。
    std::shared_ptr<const IStreamLayerFactory> tls;
    // 非阻塞 connect 的超时，到点按失败（ETIMEDOUT）重试；否则连到黑洞地址要等内核 SYN 重试约 2 分钟。
    std::chrono::milliseconds connect_timeout{5000};
    ConnectFailedCallback on_connect_failed; // 空 = 不通知（仍会记日志）
};

class TcpClient final : public INetClient
{
public:
    // 连接与重连定时器都在这个 loop 上（见 StreamDialer）。
    TcpClient(EventLoop& loop,
              const TcpEndpoint& peer,
              TcpClientOptions options,
              ReconnectPolicy policy,
              IConnectionHandler& handler,
              FrameCodecFactory factory);

    [[nodiscard]] int Start() override { return dialer_.Start(); }
    void Stop() override { dialer_.Stop(); }
    [[nodiscard]] SendResult Send(SharedBuffer payload) override { return dialer_.Send(std::move(payload)); }
    ConnectionHandle handle() const noexcept override { return dialer_.handle(); }
    const Endpoint& endpoint() const noexcept override { return dialer_.endpoint(); }

    // 对端地址（构造时给的）。
    TcpEndpoint peer() const;

private:
    StreamDialer dialer_;
};

} // namespace breeze
