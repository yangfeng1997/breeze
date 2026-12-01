// 字节流（TCP / UDS）客户端里管连接与重连生命周期的那一层：连接一个对端并自动重连。设计见 docs/网络库设计.md §4.1 / §4.8。
//
// 内部类，不是公开接口，也不是 INetClient：TcpClient / UdsClient 各自实现 INetClient，内部组合一个 StreamDialer，
// 这份逻辑只写一份；连接与握手的状态机是它里面的 Connector。收通用的 Endpoint 与 StreamClientOptions（stream_options.h），
// 测试里直接用它写 TCP / UDS 通用的用例。
//
// 一个对象一个对端，固定在第一次 Start() 时选定的一个 loop 上（重连定时器也在那里），自己不建线程。
// 状态 Idle ⇄ Running：Start() 在 Idle 下合法，Running 下重复调用是编程错误；Stop() 回到 Idle。
// 断线 fail-fast：连接断开立即 OnClosed，随后按 ReconnectPolicy 重连（无限重试）；未连通时 Send 立即返回
// Closed，不暗中缓冲。
//
// 生命周期同 StreamListener：handler 只持引用，须比 loop 的 Shutdown 活得久，factory 按值持有；
// StreamDialer 对象自己也须覆盖到 Shutdown 返回之后。析构时若 loop 仍在运行，会先同步停掉（保险，不是用法）。

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

#include "base/buffer/shared_buffer.h"
#include "base/net/codec/frame_codec_interface.h"
#include "base/net/connection/connection_handle.h"
#include "base/net/connection/connection_handler_interface.h"
#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_client_interface.h"
#include "base/net/connection/send_result.h"
#include "base/net/endpoint/endpoint.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/stream/reconnect_policy.h"
#include "base/net/stream/stream_layer_interface.h"
#include "base/net/stream/stream_options.h"
#include "base/net/tcp/tcp_options.h"

namespace breeze
{

class StreamDialer
{
public:
    // 连接与重连定时器都在这个 loop 上（用户自己驱动的 loop 要求 driven_by_caller；group 里的 loop 也行），Start 可以在 Run 之前调用。
    // 客户端只有一两条连接，只需要一个 loop。停机用 EventLoop::Shutdown（或所属 group 的 Shutdown）。
    StreamDialer(EventLoop& loop,
                 const Endpoint& endpoint,
                 StreamClientOptions options,
                 ReconnectPolicy policy,
                 IConnectionHandler& handler,
                 FrameCodecFactory factory);
    // 从别的线程销毁：同步停，等被关掉的连接把 OnClosed 回调完才返回；
    // 在 loop 线程的回调里销毁：交给 loop 推迟销毁（不等自己）。
    ~StreamDialer();

    StreamDialer(const StreamDialer&) = delete;
    StreamDialer& operator=(const StreamDialer&) = delete;

    // 任意线程。投递到所属 loop 串行处理，所以先 Stop 再 Start
    // 的顺序有保证， 先 Stop 再 Start 也不会并存两条连接（旧连接的 OnClosed 先于新连接的 OnConnected）。
    // 只返回参数类错误：选项不合法 EINVAL（connect_timeout ≤ 0、ReconnectPolicy::Valid() 为假）、
    // 端点是 UDP（数据报）返回 EPROTONOSUPPORT；
    // 连接建立失败走 on_connect_failed。loop 正在 / 已经停机返回 ESHUTDOWN（回调里 Start()
    // 恰好撞上停机时不会让进程中止）。
    [[nodiscard]] int Start();

    // 任意线程。停止重连并关闭当前连接（等价 Close()；要优雅关闭，业务先对句柄调 CloseGracefully），回到 Idle，不等待。
    // 该连接的 OnClosed 仍会且仅会触发一次，在它之后本 client 不再有任何回调。对 Idle 是空操作。
    void Stop();

    // 经当前连接发送。未连通 → Closed，不缓冲。线程安全。
    [[nodiscard]] SendResult Send(SharedBuffer payload);

    // 当前连接的句柄，没有连接时 raw() == 0。IO 线程在连接 / 断开时更新。
    ConnectionHandle handle() const noexcept;

    const Endpoint& endpoint() const noexcept { return endpoint_; }

private:
    struct Impl;

    const Endpoint endpoint_;
    // 句柄等状态都在 Impl 里：投给 loop 的任务各持一份，析构之后 Connector 还在回调时对象不销毁。
    std::shared_ptr<Impl> impl_;
};

} // namespace breeze
