// UDS 客户端：连接一个 UdsEndpoint 并自动重连。与 TcpClient 并列，各自实现 INetClient，内部组合同一个 StreamDialer
// （重连 / 超时 / 状态逻辑只写了一份）；UDS 的选项里没有 TCP 专有的 keepalive 等。
// 对端 sidecar 还没创建 socket 文件（ENOENT）时按退避重试。
// 生命周期、Start / Stop / Send 的约定见 stream/internal/stream_dialer.h。

#pragma once

#include <chrono>

#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_client_interface.h"
#include "base/net/stream/internal/stream_dialer.h"
#include "base/net/uds/uds_endpoint.h"

namespace breeze
{

struct UdsClientOptions
{
    ConnectionOptions connection; // 水位、idle_timeout
    // 非阻塞 connect 的超时，到点按失败（ETIMEDOUT）重试。
    std::chrono::milliseconds connect_timeout{5000};
    ConnectFailedCallback on_connect_failed; // 空 = 不通知（仍会记日志）
};

class UdsClient final : public INetClient
{
public:
    // 连接与重连定时器都在这个 loop 上（见 StreamDialer）。
    UdsClient(EventLoop& loop,
              const UdsEndpoint& peer,
              UdsClientOptions options,
              ReconnectPolicy policy,
              IConnectionHandler& handler,
              FrameCodecFactory factory);

    [[nodiscard]] int Start() override { return dialer_.Start(); }
    void Stop() override { dialer_.Stop(); }
    [[nodiscard]] SendResult Send(SharedBuffer payload) override { return dialer_.Send(std::move(payload)); }
    ConnectionHandle handle() const noexcept override { return dialer_.handle(); }
    const Endpoint& endpoint() const noexcept override { return dialer_.endpoint(); }

    // 对端地址（构造时给的）。
    UdsEndpoint peer() const;

private:
    StreamDialer dialer_;
};

} // namespace breeze
