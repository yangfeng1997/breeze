#include "base/net/stream/stream_server.h"

#include <cerrno>
#include <chrono>
#include <utility>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/stream/internal/acceptor.h"
#include "base/net/stream/internal/loop_source.h"
#include "base/net/stream/internal/stream_connection.h"
#include "base/net/stream/internal/stream_socket_config.h"

namespace breeze
{

struct StreamServer::Impl
{
    Impl(LoopSource s, Endpoint ep, StreamServerOptions o, IConnectionHandler& h, FrameCodecFactory f)
        : src(s)
        , endpoint(std::move(ep))
        , options(std::move(o))
        , handler(h)
        , factory(std::move(f))
    {
    }

    LoopSource src;
    Endpoint endpoint;
    StreamServerOptions options;
    IConnectionHandler& handler;
    const FrameCodecFactory factory;

    EventLoop* loop = nullptr; // Acceptor 所在的 loop，Start 时选定
    std::unique_ptr<Acceptor> acceptor;
    EventLoop::HookId hook = 0;
    bool stopped = false; // 只在 loop 线程访问：Stop 先于 Attach 到达时（跨线程投递的顺序不保证），Attach 不再登记

    // 过载时每秒可能有成千上万条连接被拒，日志限频（只在 accept 所在线程访问）。
    EventLoop::Clock::time_point last_reject_log{};
    std::uint64_t suppressed_rejects = 0;

    void AttachOnLoop();
    void StopOnLoop();
    void OnAccept(UniqueFd fd, std::optional<Endpoint> peer);
    void Adopt(EventLoop& target, UniqueFd fd, PeerInfo info);
    bool ShouldLogReject();
};

void StreamServer::Impl::AttachOnLoop()
{
    if (stopped)
        return;
    if (const int e = acceptor->Attach(); e != 0)
    {
        // 登记失败是可恢复的资源耗尽（ENOSPC / ENOMEM）；bind / listen 已经成功，这里没有调用方可以返回错误，记日志并收尾。
        LOG_ERROR("StreamServer 登记监听 fd 失败 endpoint={} errno={}", acceptor->endpoint().ToString(), e);
        acceptor->Stop();
        return;
    }
    // 停机时 loop 自己停掉 accept：group 不认识 StreamServer，只认钩子。
    hook = loop->AddShutdownHook([this] { StopOnLoop(); });
}

void StreamServer::Impl::StopOnLoop()
{
    stopped = true;
    if (acceptor)
        acceptor->Stop();
    if (hook != 0)
    {
        loop->RemoveShutdownHook(hook);
        hook = 0;
    }
}

bool StreamServer::Impl::ShouldLogReject()
{
    const auto now = EventLoop::Clock::now();
    if (now - last_reject_log < std::chrono::seconds(1))
    {
        ++suppressed_rejects;
        return false;
    }
    last_reject_log = now;
    return true;
}

// 在 accept 所在 loop 的线程上：过滤 → 选 loop 并预留名额 → 交给目标 loop。
void StreamServer::Impl::OnAccept(UniqueFd fd, std::optional<Endpoint> peer)
{
    PeerInfo info;
    info.endpoint = std::move(peer);
    ConfigureSocket(fd.get(), endpoint.kind(), options.tcp, info); // 差异只在建立时；UDS 在这里取到 credentials

    LoopStats& st = loop->stats();
    if (options.accept_filter && !options.accept_filter(info))
    {
        LoopStats::Bump(st.rejected_filter); // fd 随之关闭，没有任何回调
        return;
    }

    // 目标 loop：连接数最少的。名额在这里（accept 线程）先占，连接真正建起来（在目标线程上）之前也算在内，
    // 所以一阵突发 accept 不会因为投递还没落地就全挑同一个 loop，也不会超过容量。
    EventLoop& target = src.PickIoLoop();
    if (!target.table().TryReserve())
    {
        // PickLoop 选的是最少的，它都满了就是所有 loop 都满。
        LoopStats::Bump(st.rejected_full);
        if (ShouldLogReject())
            LOG_WARN("连接表已满，拒绝新连接 endpoint={}（此前被限频略去 {} 条）",
                     acceptor->endpoint().ToString(), // 实际绑定的地址：配置里端口可能是 0
                     std::exchange(suppressed_rejects, 0));
        return;
    }

    if (&target == loop)
    {
        Adopt(target, std::move(fd), std::move(info));
        return;
    }
    target.Post([this, &target, fd = std::move(fd), info = std::move(info)]() mutable
                { Adopt(target, std::move(fd), std::move(info)); });
}

// 在目标 loop 的线程上建连接。codec 也在这里创建：FrameCodecFactory 本来就要求线程安全。
void StreamServer::Impl::Adopt(EventLoop& target, UniqueFd fd, PeerInfo info)
{
    if (!target.accepting())
    {
        target.table().Unreserve(); // 正在停机：丢掉，不产生回调
        return;
    }
    StreamConnection* c = StreamConnection::Create(target,
                                                   std::move(fd),
                                                   std::move(info),
                                                   handler,
                                                   factory(),
                                                   options.connection,
                                                   options.tls.get(),
                                                   LayerRole::Server);
    if (c->Establish())
        LoopStats::Bump(target.stats().accepted);
    else
        LoopStats::Bump(target.stats().rejected_resource); // epoll 登记失败：Establish 已记日志，只关了这一条
}

StreamServer::StreamServer(EventLoopGroup& group,
                           const Endpoint& endpoint,
                           StreamServerOptions options,
                           IConnectionHandler& handler,
                           FrameCodecFactory factory)
    : endpoint_(endpoint)
    , impl_(std::make_shared<Impl>(LoopSource::Of(group), endpoint, std::move(options), handler, std::move(factory)))
{
}

StreamServer::StreamServer(EventLoop& base,
                           const Endpoint& endpoint,
                           StreamServerOptions options,
                           IConnectionHandler& handler,
                           FrameCodecFactory factory,
                           EventLoopGroup* workers)
    : endpoint_(endpoint)
    , impl_(std::make_shared<Impl>(LoopSource::Of(base, workers), endpoint, std::move(options), handler, std::move(factory)))
{
}

StreamServer::~StreamServer()
{
    Impl& m = *impl_;
    if (m.loop == nullptr || !m.src.Running())
        return; // 没 Start 过；或已经停机：Acceptor 已被停机钩子停掉，这里的析构不再碰 loop
    EventLoop* loop = m.loop;
    if (loop->RunningInThisThread())
    {
        // 在 loop 线程的回调里销毁：不能等自己，也不能当场销毁——Acceptor 的 Channel 可能还在本轮 Dispatch 的就绪列表里。
        // 交给 loop 推迟销毁（Envoy 的 deferredDelete、Folly 的 DelayedDestruction 同一思路）；最后一份引用在那个任务里释放。
        loop->Post([impl = std::move(impl_)] { impl->StopOnLoop(); });
        return;
    }
    // 其他线程：同步停。返回之后不会再有这个服务端的 accept，监听端口随之释放。
    (void)loop->CallSync(
        [&m]
        {
            m.StopOnLoop();
            return 0;
        });
}

int StreamServer::Start()
{
    Impl& m = *impl_;
    if (m.endpoint.kind() == Endpoint::Kind::Udp)
        return EPROTONOSUPPORT; // 数据报端点要数据报的服务端（rudp），字节流的不收
    if (m.options.tls && m.endpoint.kind() != Endpoint::Kind::Tcp)
        return EPROTONOSUPPORT; // 层（TLS）只用于 TCP；UDS 上配了它不能静默忽略
    if (!m.src.Running())
    {
        if (m.src.Stopping())
            return ESHUTDOWN; // group / loop 正在 / 已经停机
        LOG_FATAL("StreamServer::Start 之前必须已 EventLoopGroup::Start() 成功 endpoint={}", m.endpoint.ToString());
    }
    if (m.acceptor)
        LOG_FATAL("StreamServer 重复 Start endpoint={}", m.endpoint.ToString());

    m.loop = &m.src.PickControlLoop();
    m.acceptor = std::make_unique<Acceptor>(*m.loop,
                                            m.endpoint,
                                            [&m](UniqueFd fd, std::optional<Endpoint> peer)
                                            { m.OnAccept(std::move(fd), std::move(peer)); });
    // socket / bind / listen 在本线程做完，失败的 errno 直接返回；只有登记进 loop 要投过去。
    if (const int rc = m.acceptor->Prepare(m.options.backlog); rc != 0)
    {
        m.acceptor.reset(); // Prepare 失败时没有残留 fd
        m.loop = nullptr;
        return rc;
    }
    endpoint_ = m.acceptor->endpoint();
    m.loop->Post([impl = impl_] { impl->AttachOnLoop(); });
    return 0;
}

void StreamServer::Stop()
{
    Impl& m = *impl_;
    if (m.loop == nullptr)
        return;
    m.loop->Post([impl = impl_] { impl->StopOnLoop(); });
}

} // namespace breeze
