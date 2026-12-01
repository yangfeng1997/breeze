// 字节流（TCP / UDS）服务端里管监听生命周期的那一层：acceptor 在 base loop 上，accept 之后过滤，把连接分到 workers 里连接数最少的
// loop 上（没有 workers 就留在 base 上），停机钩子、跨线程销毁也在这里。设计见 docs/网络库设计.md §4.1 / §4.4 / §4.8。
//
// 内部类，不是公开接口，也不是 INetServer：TcpServer / UdsServer 各自实现 INetServer，内部组合一个 StreamListener，
// 这份逻辑只写一份。真正 accept 一个 fd 的是它里面的 Acceptor；TCP 与 UDS 的差异（SO_REUSEADDR、socket 文件、PeerCredentials……）
// 留在 Acceptor 与 stream_socket_config 里按端点种类分支，没有做成多态。收通用的 Endpoint 与 StreamServerOptions（stream_options.h），
// 测试里直接用它写 TCP / UDS 通用的用例。
//
// 一个对象一个 endpoint：gate 要同时监听 TCP 与 UDS，就建一个 TcpServer 和一个 UdsServer、共用 base 与 workers。
//
// 生命周期：handler 只持引用，调用方保证它比 loop 的 Shutdown 活得久（Shutdown 之后不再有回调）；factory 按值持有。
// StreamListener 对象自己也必须覆盖到 Shutdown 返回之后——Stop() 是异步的，loop 上可能仍有引用 this 的任务。
// 析构时若 loop 仍在运行，会先同步停掉 accept（保险，不是用法）。

#pragma once

#include <sys/socket.h>

#include <functional>
#include <memory>

#include "base/net/codec/frame_codec_interface.h"
#include "base/net/connection/connection_handler_interface.h"
#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_server_interface.h"
#include "base/net/endpoint/endpoint.h"
#include "base/net/endpoint/peer_info.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/stream/stream_layer_interface.h"
#include "base/net/stream/stream_options.h"
#include "base/net/tcp/tcp_options.h"

namespace breeze
{

class StreamListener
{
public:
    // acceptor 在 base loop 上（跑在用户自己的线程里要求 driven_by_caller，或是 EventLoopGroup 里的 loop），Start 可以在 Run 之前调用；
    // workers 非空：新连接分发到 workers 里连接数最少的 loop 上，空：连接也留在 base 上（muduo 的 setThreadNum(0)）。
    // base 也可以是 workers 里的一个 loop（N 个 loop 平等，accept 在其中一个上）。停机用 EventLoop::Shutdown 或 workers 的 Shutdown。
    StreamListener(EventLoop& base,
                 const Endpoint& endpoint,
                 StreamServerOptions options,
                 IConnectionHandler& handler,
                 FrameCodecFactory factory,
                 EventLoopGroup* workers = nullptr);
    ~StreamListener();

    StreamListener(const StreamListener&) = delete;
    StreamListener& operator=(const StreamListener&) = delete;

    // workers（给了的话）必须已 Start（否则是编程错误，LOG_FATAL）；只能调用一次；任意线程。socket / bind / listen 在调用线程里做完，
    // 失败的 errno 直接返回；只有“把监听 fd 登记进 loop”投给 loop 线程，之前到达的连接在内核 backlog 里排着。
    // 0 = 成功，否则 errno（EADDRINUSE、EACCES、ENAMETOOLONG……），失败时已回滚；loop 正在 / 已经停机返回 ESHUTDOWN；
    // 端点是 UDP（数据报）返回 EPROTONOSUPPORT：字节流的服务端不收它。
    [[nodiscard]] int Start();

    // 只停 accept，已接受的连接继续服务，由 loop 的 Shutdown 收尾。异步；对没 Start 过的对象是空操作。
    // 析构：从别的线程销毁时同步停 accept，返回之后端口已释放；在 loop 线程的回调里销毁时交给 loop 推迟销毁（不等自己）。
    void Stop();

    // 实际绑定的地址：端口填 0 时 Start 成功之后这里是系统分配的端口。Start 之前就是构造时给的 endpoint。
    const Endpoint& endpoint() const noexcept { return endpoint_; }

private:
    struct Impl;

    Endpoint endpoint_;
    std::shared_ptr<Impl> impl_; // 投给 loop 的任务各持一份：析构之后任务还在时对象不销毁
};

} // namespace breeze
