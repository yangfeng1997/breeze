#include "base/net/stream/stream_client.h"

#include <cerrno>
#include <chrono>
#include <thread>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/group_access.h"
#include "base/net/loop/release_when.h"
#include "base/net/stream/internal/connector.h"
#include "base/net/stream/internal/loop_source.h"

namespace breeze
{

struct StreamClient::Impl
{
    Impl(LoopSource s, StreamClientOptions o, ReconnectPolicy p, IConnectionHandler& h, const IFrameCodecFactory& f)
        : src(s)
        , options(std::move(o))
        , policy(p)
        , handler(h)
        , factory(f)
    {
    }

    LoopSource src;
    std::atomic<std::uint64_t> handle{0}; // 当前连接的句柄（0 = 无）：IO 线程写，任意线程读；Connector 持有它的引用
    StreamClientOptions options; // 第一次 Start 时整个移进 Connector
    ReconnectPolicy policy;
    IConnectionHandler& handler;
    const IFrameCodecFactory& factory;

    EventLoop* loop = nullptr; // 第一次 Start 时选定，此后固定
    std::unique_ptr<Connector> connector;
    EventLoop::HookId hook = 0; // 只在 loop 线程访问

    void StartOnLoop();
    void StopOnLoop();
};

void StreamClient::Impl::StartOnLoop()
{
    if (hook == 0) // 停机时 loop 自己停掉重连：group 不认识 StreamClient，只认钩子
    {
        hook = loop->AddShutdownHook(
            [this]
            {
                hook = 0; // 钩子执行完就被清掉了
                connector->Detach();
            });
    }
    connector->Start();
}

void StreamClient::Impl::StopOnLoop()
{
    connector->Stop();
}

StreamClient::StreamClient(EventLoopGroup& group,
                           const Endpoint& endpoint,
                           StreamClientOptions options,
                           ReconnectPolicy policy,
                           IConnectionHandler& handler,
                           const IFrameCodecFactory& factory)
    : endpoint_(endpoint)
    , impl_(std::make_shared<Impl>(LoopSource::Of(group), std::move(options), policy, handler, factory))
{
}

StreamClient::StreamClient(EventLoop& loop,
                           const Endpoint& endpoint,
                           StreamClientOptions options,
                           ReconnectPolicy policy,
                           IConnectionHandler& handler,
                           const IFrameCodecFactory& factory)
    : endpoint_(endpoint)
    , impl_(std::make_shared<Impl>(LoopSource::Of(loop), std::move(options), policy, handler, factory))
{
}

StreamClient::~StreamClient()
{
    Impl& m = *impl_;
    if (m.connector == nullptr || !m.src.Running())
        return; // 没 Start 过；或已经停机，停机钩子已经处理过
    EventLoop* loop = m.loop;
    if (loop->RunningInThisThread())
    {
        // 在 loop 线程的回调里销毁：不能等自己（被关掉的连接的 OnClosed 要等本线程回到 loop 才会回调）。
        // 交给 loop 推迟销毁：先 Stop，再等被关掉的连接把 OnClosed 回调完才释放（回调经 Connector 里的转发器）。
        loop->Post(
            [loop, impl = std::move(impl_)]() mutable
            {
                impl->connector->Stop();
                if (impl->hook != 0)
                {
                    loop->RemoveShutdownHook(impl->hook);
                    impl->hook = 0;
                }
                Impl* raw = impl.get();
                ReleaseWhen(*loop, std::move(impl), [raw] { return !raw->connector->awaiting_closed(); });
            });
        return;
    }
    // 其他线程：同步停，并等被关掉的连接把 OnClosed 回调完再返回——这期间回调里仍然可以用本 client，
    // 返回之后不会再有任何回调进 handler（业务可以随后销毁 handler）。
    (void)loop->CallSync(
        [&m]
        {
            m.connector->Stop();
            if (m.hook != 0)
            {
                m.loop->RemoveShutdownHook(m.hook);
                m.hook = 0;
            }
            return 0;
        });
    for (int i = 0; i < 5000 && m.connector->awaiting_closed(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

int StreamClient::Start()
{
    Impl& m = *impl_;
    if (endpoint_.kind() == Endpoint::Kind::Udp)
        return EPROTONOSUPPORT; // 数据报端点要数据报的客户端（rudp），字节流的不收
    if (m.options.tls && endpoint_.kind() != Endpoint::Kind::Tcp)
        return EPROTONOSUPPORT; // 层（TLS）只用于 TCP；UDS 上配了它不能静默忽略（options 第一次 Start 才移进 Connector）
    if (!m.src.Running())
    {
        // 回调里 Start()（文档允许）可能恰好撞上停机：返回 ESHUTDOWN，不是编程错误。
        if (m.src.Stopping())
            return ESHUTDOWN;
        LOG_FATAL("StreamClient::Start 之前必须已 EventLoopGroup::Start() 成功 endpoint={}", endpoint_.ToString());
    }
    if (m.connector == nullptr)
    {
        if (m.options.connect_timeout.count() <= 0 || !m.policy.Valid())
            return EINVAL;
        m.loop = &m.src.PickControlLoop();
        m.connector = std::make_unique<Connector>(
            *m.loop, endpoint_, std::move(m.options), m.policy, m.handler, m.factory, m.handle);
    }
    m.loop->Post([impl = impl_] { impl->StartOnLoop(); });
    return 0;
}

void StreamClient::Stop()
{
    Impl& m = *impl_;
    if (m.connector == nullptr)
        return;
    m.loop->Post([impl = impl_] { impl->StopOnLoop(); });
}

ConnectionHandle StreamClient::handle() const noexcept
{
    return ConnectionHandle(impl_->handle.load(std::memory_order_acquire));
}

SendResult StreamClient::Send(SharedBuffer payload)
{
    const ConnectionHandle h = handle();
    if (!h.valid())
        return SendResult::Closed;
    return h.Send(std::move(payload));
}

} // namespace breeze
