// 字节流（TCP / UDS）服务端与客户端的通用选项。NetModule 按地址前缀（tcp:// / tls:// / ws:// / unix://）分派，
// 对外就收这两个结构；要类型化的选项（编译期保证 TCP 专有的字段写不到 UDS 上）用 TcpServerOptions / UdsServerOptions
// 等。内部的 StreamListener / StreamDialer 收的也是它们。

#pragma once

#include <sys/socket.h>

#include <chrono>
#include <memory>

#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_client_interface.h"
#include "base/net/connection/net_server_interface.h"
#include "base/net/stream/stream_layer_interface.h"
#include "base/net/tcp/tcp_options.h"

namespace breeze
{

struct StreamServerOptions
{
    ConnectionOptions connection; // 水位、idle_timeout、handshake_timeout：对每条被接受的连接生效
    TcpOptions tcp; // keepalive 等：只对 TCP 端点生效，UDS 端点不看它（TcpServer / UdsServer 的选项里按传输分开）
    // 字节流层（TLS）：空 = 明文。只对 TCP 端点有意义，UDS 端点配了它 Start() 返回 EPROTONOSUPPORT（不静默忽略）。
    // 与 codec 互相独立：`tls` = 层 + LengthPrefix，`wss` = 层 + WebSocket。工厂被所有 loop 的线程并发用，须线程安全。
    std::shared_ptr<const IStreamLayerFactory> tls;
    AcceptFilter accept_filter; // 空 = 全部接受
    int backlog = SOMAXCONN;    // 内核还会按 net.core.somaxconn 截断
};

struct StreamClientOptions
{
    ConnectionOptions connection; // 水位、idle_timeout、handshake_timeout
    TcpOptions tcp;               // keepalive 等：只对 TCP 端点生效，UDS 端点不看它
    // 字节流层（TLS）：空 = 明文。只对 TCP 端点有意义，UDS 端点配了它 Start() 返回 EPROTONOSUPPORT。
    // 握手失败（证书不对、握手超时……）按连接失败处理：退避重试并触发 on_connect_failed，errno 是固定映射的
    // （ETIMEDOUT / EPROTO / ECONNRESET ……），不是 TLS 库的错误码。
    std::shared_ptr<const IStreamLayerFactory> tls;
    // 非阻塞 connect 的超时，到点按失败（ETIMEDOUT）重试；否则连到黑洞地址要等内核 SYN 重试约 2 分钟。
    std::chrono::milliseconds connect_timeout{5000};
    ConnectFailedCallback on_connect_failed; // 空 = 不通知（仍会记日志）
};

} // namespace breeze
