#include "base/net/kcp/kcp_client.h"

#include <cerrno>
#include <thread>
#include <utility>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/loop/release_when.h"
#include "base/net/stream/internal/loop_source.h"
#include "base/net/kcp/internal/kcp_connection.h"
#include "base/net/kcp/internal/udp_socket.h"

namespace breeze
{

namespace
{

// Reject 的原因映射成 errno，给 on_connect_failed。
int ErrnoFor(std::uint8_t reason) noexcept
{
    switch (static_cast<kcp::RejectReason>(reason))
    {
        case kcp::RejectReason::Ticket:
            return EACCES;
        case kcp::RejectReason::Busy:
            return EBUSY;
        case kcp::RejectReason::Filtered:
            return EPERM;
        case kcp::RejectReason::Version:
            return EPROTO;
        case kcp::RejectReason::Stopping:
            return ESHUTDOWN;
    }
    return ECONNREFUSED; // 不认识的原因码
}

static_assert(std::is_same_v<decltype(KcpTicket::token), kcp::Token>);

} // namespace

// 状态：Idle → Handshaking → Connected → Closing → Idle。Closing 是 Stop 关掉了连接、但它的 OnClosed 还没回调的间隙：
// 这期间 Start 要等 OnClosed 之后再开始，否则旧连接的收尾会拆掉新连接的 socket 与定时器。
struct KcpClient::Impl final : IDatagramHandler, KcpConnection::Owner, IConnectionHandler
{
    enum class State : std::uint8_t
    {
        Idle,
        Handshaking,
        Connected,
        Closing,
    };

    Impl(LoopSource s, Endpoint ep, KcpClientOptions o, IConnectionHandler& h)
        : src(s)
        , server(std::move(ep))
        , options(std::move(o))
        , handler(h)
        , ticket(options.ticket)
    {
    }

    LoopSource src;
    Endpoint server;
    KcpClientOptions options;
    IConnectionHandler& handler;
    std::atomic<std::uint64_t> handle{0}; // 当前连接的句柄（0 = 无）：IO 线程写，任意线程读

    std::mutex ticket_mu; // SetTicket（任意线程）与 Start（读）
    KcpTicket ticket;

    EventLoop* loop = nullptr; // 第一次 Start 时选定，此后固定

    // 以下只在 loop 线程访问。
    State state = State::Idle;
    std::unique_ptr<UdpSocket> socket; // 关闭后对象留着（可能就在它的 OnDatagram 里），下次 Start 时才销毁
    KcpConnection* conn = nullptr;
    KcpTicket active; // 本次握手用的
    int last_error = 0;
    EventLoop::TimerId hello_timer = 0;
    EventLoop::TimerId deadline_timer = 0;
    EventLoop::TimerId tick_timer = 0;
    EventLoop::TimerId ping_timer = 0;
    EventLoop::TimerId restart_timer = 0; // HandleClosed 排的"旧连接收尾之后重新开始"：销毁之前必须取消，否则它会在 Impl 之后触发
    EventLoop::HookId hook = 0;
    bool shutting_down = false; // 停机或析构：不再开始新的握手
    bool restart_pending = false;
    KcpTicket restart_ticket;
    // 连接建立到它的 OnClosed 回调完成：析构要等它变回 false（回调里还在用 Impl）。
    std::atomic<bool> awaiting_closed{false};

    void StartOnLoop(const KcpTicket& t);
    void StopOnLoop();
    void FailHandshake(int err);
    void CancelHandshakeTimers();
    void CancelRunTimers();
    void SendHello();
    void SendAbort();
    void OnHelloTimer();
    void OnAccepted();
    void ArmTick();
    void ArmPing();
    void HandleClosed(IConnection& c, CloseReason reason, int err);

    // IDatagramHandler
    void OnDatagram(const sockaddr_storage&, socklen_t, std::span<const std::byte> data) override;
    void OnSocketError(int err) override
    {
        if (state == State::Handshaking)
            last_error = err; // 握手期间记下来，超时时报告；连通之后的 ICMP 错误不关会话
    }
    // KcpConnection::Owner
    void OnConnectionDetached(KcpConnection& c) noexcept override
    {
        if (conn == &c)
            conn = nullptr; // Tick / 心跳不再碰它
    }
    // 客户端只有一条会话，定时器一直在跑，不需要活跃表。
    void OnConnectionWake(KcpConnection&) noexcept override {}
    // IConnectionHandler：转发给业务，OnClosed 时先收尾
    void OnConnected(IConnection& c) noexcept override { handler.OnConnected(c); }
    void OnMessage(IConnection& c, std::span<const std::byte> payload) noexcept override
    {
        handler.OnMessage(c, payload);
    }
    void OnClosed(IConnection& c, CloseReason reason, int err) noexcept override { HandleClosed(c, reason, err); }
};

// ---- 握手 ----

void KcpClient::Impl::StartOnLoop(const KcpTicket& t)
{
    if (shutting_down)
        return;
    if (state == State::Closing)
    {
        restart_pending = true; // 旧连接的 OnClosed 之后再开始
        restart_ticket = t;
        return;
    }
    if (state != State::Idle)
        LOG_FATAL("KcpClient::Start 在 Running 状态下重复调用 server={}", server.ToString());
    active = t;
    last_error = 0;
    socket.reset();
    state = State::Handshaking;
    if (const int e = UdpSocket::OpenClient(*loop, server, options.kcp, *this, socket); e != 0)
    {
        FailHandshake(e);
        return;
    }
    SendHello();
    hello_timer = loop->RunAfter(options.hello_interval,
                                 [this]
                                 {
                                     hello_timer = 0;
                                     OnHelloTimer();
                                 });
    deadline_timer = loop->RunAfter(options.connect_timeout,
                                    [this]
                                    {
                                        deadline_timer = 0;
                                        SendAbort();
                                        FailHandshake(last_error != 0 ? last_error : ETIMEDOUT);
                                    });
}

void KcpClient::Impl::SendHello()
{
    const kcp::Control c = kcp::EncodeHello(active.conv, active.token);
    if (const int e = socket->Send({}, c.view(), nullptr, 0); e != 0)
        last_error = e; // 之前的 ICMP 不可达等；继续重试，超时时报告
}

// 放弃握手时告诉服务端：Accept 可能只是丢了或来晚了，服务端那边其实已经建好会话；不通知，
// 它就只能等空闲超时才回收（默认不开）。尽力而为，发一个；服务端没有这个会话时会当成陌生来源忽略。
void KcpClient::Impl::SendAbort()
{
    if (socket && socket->open())
        (void)socket->Send(
            {}, kcp::EncodeClose(active.conv, static_cast<std::uint8_t>(CloseReason::LocalClose)).view(), nullptr, 0);
}

void KcpClient::Impl::OnHelloTimer()
{
    if (state != State::Handshaking)
        return;
    SendHello();
    hello_timer = loop->RunAfter(options.hello_interval,
                                 [this]
                                 {
                                     hello_timer = 0;
                                     OnHelloTimer();
                                 });
}

void KcpClient::Impl::CancelHandshakeTimers()
{
    if (hello_timer != 0)
        loop->Cancel(hello_timer);
    if (deadline_timer != 0)
        loop->Cancel(deadline_timer);
    hello_timer = deadline_timer = 0;
}

// 握手失败：关 socket、回到 Idle，再回调（回调里直接 Start() 是合法的：它只是投递）。
// 可能就在 socket 的 OnDatagram 里被调用，所以只关 fd，不销毁对象。
void KcpClient::Impl::FailHandshake(int err)
{
    CancelHandshakeTimers();
    if (socket)
        socket->Close();
    state = State::Idle;
    LOG_WARN("kcp 握手 {} 失败 errno={}", server.ToString(), err);
    if (options.on_connect_failed)
        options.on_connect_failed(err, false);
}

void KcpClient::Impl::OnDatagram(const sockaddr_storage&, socklen_t, std::span<const std::byte> data)
{
    LoopStats& st = loop->stats();
    const auto packet = kcp::Parse(data);
    if (!packet)
    {
        LoopStats::Bump(st.datagrams_dropped);
        return;
    }
    if (state == State::Handshaking)
    {
        if (packet->type == kcp::PacketType::Accept && packet->conv == active.conv &&
            packet->version == kcp::kVersion)
            OnAccepted();
        else if (packet->type == kcp::PacketType::Reject)
            FailHandshake(ErrnoFor(packet->reason));
        else
            LoopStats::Bump(st.datagrams_dropped); // 比 Accept 先到的数据：丢，KCP 会重传
        return;
    }
    if (state != State::Connected || conn == nullptr)
    {
        LoopStats::Bump(st.datagrams_dropped);
        return;
    }
    if (packet->type == kcp::PacketType::Accept)
        return; // Hello 重传与 Accept 交叉：多出来的 Accept，正常
    conn->OnPacket(*packet);
}

void KcpClient::Impl::OnAccepted()
{
    CancelHandshakeTimers();
    if (!loop->table().TryReserve())
    {
        FailHandshake(ENOMEM); // 本 loop 的连接表满了
        return;
    }
    PeerInfo info;
    info.endpoint = server;
    KcpConnection* c = KcpConnection::Create(
        *loop, *socket, nullptr, 0, active.conv, std::move(info), *this, *this, options.connection, options.kcp);
    if (c == nullptr)
    {
        loop->table().Unreserve();
        FailHandshake(ENOMEM);
        return;
    }
    conn = c;
    state = State::Connected;
    awaiting_closed.store(true, std::memory_order_release);
    // 句柄先于 OnConnected 发布：OnConnected 里就能经 KcpClient::Send 发数据。
    handle.store(c->handle().raw(), std::memory_order_release);
    ArmTick();
    ArmPing();
    c->Establish();
    LoopStats::Bump(loop->stats().connected);
}

// ---- 连通之后：定时推进与心跳 ----

void KcpClient::Impl::ArmTick()
{
    tick_timer = loop->RunAfter(std::chrono::milliseconds(options.kcp.interval_ms),
                                [this]
                                {
                                    tick_timer = 0;
                                    if (conn == nullptr)
                                        return;
                                    conn->Tick(KcpNowMs());
                                    ArmTick();
                                });
}

void KcpClient::Impl::ArmPing()
{
    if (options.ping_interval.count() <= 0)
        return;
    ping_timer = loop->RunAfter(options.ping_interval,
                                [this]
                                {
                                    ping_timer = 0;
                                    if (conn == nullptr || conn->closed())
                                        return;
                                    (void)socket->Send({}, kcp::EncodePing(active.conv).view(), nullptr, 0);
                                    ArmPing();
                                });
}

void KcpClient::Impl::CancelRunTimers()
{
    if (tick_timer != 0)
        loop->Cancel(tick_timer);
    if (ping_timer != 0)
        loop->Cancel(ping_timer);
    tick_timer = ping_timer = 0;
}

// ---- 连接结束（NotifyClosed 里经转发器到这里）----

void KcpClient::Impl::HandleClosed(IConnection& c, CloseReason reason, int err)
{
    handle.store(0, std::memory_order_release); // 先清句柄：回调里的 Send 得到 Closed
    conn = nullptr;
    CancelRunTimers();
    if (socket)
        socket->Close(); // 回收发生在 NotifyClosed 之后，连接此后不再用 socket
    state = State::Idle;
    const bool restart = std::exchange(restart_pending, false);
    handler.OnClosed(c, reason, err);
    if (restart && !shutting_down)
    {
        // 不在这里直接开始：旧连接的槽要到本轮回收才释放，连接表恰好满时 TryReserve 会误失败。
        // 定时器下一轮才触发，那时槽已经回收。
        const KcpTicket t = restart_ticket;
        restart_timer = loop->RunAfter(std::chrono::milliseconds::zero(),
                                       [this, t]
                                       {
                                           restart_timer = 0;
                                           StartOnLoop(t);
                                       });
    }
    // 清标志必须是这里最后一步：KcpClient 的析构等的就是它，清了之后 Impl 随时可能被销毁；
    // 也必须在用户的 OnClosed 返回之后，否则析构会和还在执行的用户回调赛跑。
    awaiting_closed.store(false, std::memory_order_release);
}

void KcpClient::Impl::StopOnLoop()
{
    restart_pending = false;
    if (restart_timer != 0)
    {
        loop->Cancel(restart_timer);
        restart_timer = 0;
    }
    switch (state)
    {
        case State::Idle:
        case State::Closing:
            return;
        case State::Handshaking:
            CancelHandshakeTimers();
            SendAbort();
            if (socket)
                socket->Close();
            state = State::Idle; // 自己叫停的，不回调 on_connect_failed
            return;
        case State::Connected:
            handle.store(0, std::memory_order_release); // 先清句柄：之后 KcpClient::Send 得到 Closed
            state = State::Closing;
            if (conn != nullptr)
                conn->Close(); // 它的 OnClosed 随后回调，那时才回到 Idle
            return;
    }
}

// ---- 对外 ----

KcpClient::KcpClient(EventLoop& loop,
                       const KcpEndpoint& server,
                       KcpClientOptions options,
                       IConnectionHandler& handler)
    : server_(server.endpoint())
    , impl_(std::make_shared<Impl>(LoopSource::Of(loop), server.endpoint(), std::move(options), handler))
{
}

ConnectionHandle KcpClient::handle() const noexcept
{
    return ConnectionHandle(impl_->handle.load(std::memory_order_acquire));
}

KcpClient::~KcpClient()
{
    Impl& m = *impl_;
    if (m.loop == nullptr || !m.src.Running())
        return; // 没 Start 过；或 group 已 Shutdown，停机钩子已经处理过
    EventLoop* loop = m.loop;
    if (loop->RunningInThisThread())
    {
        // 在 loop 线程的回调里销毁：不能等自己（被关掉的连接的 OnClosed 要等本线程回到 loop 才会回调），
        // 回调栈随后还要回到 Impl 里（OnAccepted / 定时器 / HandleClosed 的收尾）。交给 loop 推迟销毁：
        // 先 Stop，再等 OnClosed 回调完才释放。Post 的任务排在此前投递的 Start / Stop 之后，所以看到的是最终状态。
        loop->Post(
            [loop, impl = std::move(impl_)]() mutable
            {
                impl->shutting_down = true;
                impl->StopOnLoop();
                if (impl->hook != 0)
                {
                    loop->RemoveShutdownHook(impl->hook);
                    impl->hook = 0;
                }
                Impl* raw = impl.get();
                ReleaseWhen(*loop, std::move(impl), [raw] { return !raw->awaiting_closed.load(std::memory_order_acquire); });
            });
        return;
    }
    // 其他线程：同步停：不然 Stop 投递的任务可能在本对象销毁之后才在 loop 上跑。
    (void)m.loop->CallSync(
        [&m]
        {
            m.shutting_down = true;
            m.StopOnLoop();
            if (m.hook != 0)
            {
                m.loop->RemoveShutdownHook(m.hook);
                m.hook = 0;
            }
            return 0;
        });
    // 被 Stop 关掉的连接要到本轮分发之后才回调 OnClosed（经转发器）：等它跑完再销毁。
    for (int i = 0; i < 5000 && m.awaiting_closed.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

int KcpClient::Start()
{
    Impl& m = *impl_;
    if (!m.src.Running())
        return ESHUTDOWN; // 回调里 Start()（文档允许）可能恰好撞上停机：返回 ESHUTDOWN，不是编程错误
    KcpTicket t;
    {
        const std::lock_guard lk(m.ticket_mu);
        t = m.ticket;
    }
    if (!t.valid() || !m.options.kcp.Valid() || m.options.connect_timeout.count() <= 0 ||
        m.options.hello_interval.count() <= 0 || m.options.ping_interval.count() < 0)
        return EINVAL;
    if (m.loop == nullptr)
        m.loop = &m.src.ControlLoop();
    m.loop->Post(
        [&m, t]
        {
            if (m.hook == 0) // 停机时 loop 自己放弃握手、不再重开：group 不认识 KcpClient，只认钩子
            {
                m.hook = m.loop->AddShutdownHook(
                    [&m]
                    {
                        m.hook = 0; // 钩子执行完就被清掉了
                        m.shutting_down = true;
                        m.StopOnLoop();
                    });
            }
            m.StartOnLoop(t);
        });
    return 0;
}

void KcpClient::Stop()
{
    Impl& m = *impl_;
    if (m.loop == nullptr)
        return;
    m.loop->Post([&m] { m.StopOnLoop(); });
}

void KcpClient::SetTicket(const KcpTicket& ticket)
{
    const std::lock_guard lk(impl_->ticket_mu);
    impl_->ticket = ticket;
}

SendResult KcpClient::Send(SharedBuffer payload)
{
    const ConnectionHandle h = handle();
    if (!h.valid())
        return SendResult::Closed;
    return h.Send(std::move(payload));
}

KcpEndpoint KcpClient::server() const { return *KcpEndpoint::From(server_); }

} // namespace breeze
