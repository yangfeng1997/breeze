#include "base/net/kcp/kcp_server.h"

#include <netinet/in.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "base/container/flat_hash_map.h"
#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/loop/release_when.h"
#include "base/net/stream/internal/loop_source.h"
#include "base/net/kcp/internal/kcp_connection.h"
#include "base/net/kcp/internal/ticket_table.h"
#include "base/net/kcp/internal/udp_socket.h"
#include "base/net/socket/socket_address.h"

namespace breeze
{

namespace
{

// 会话按来源 ip:port 固定。IPv6 的 scope id 不参与（链路本地地址在服务端场景里没有意义）。
struct AddrKey
{
    std::uint16_t family = 0;
    std::uint16_t port = 0; // 网络序，只用来比较
    std::array<std::uint8_t, 16> ip{};

    bool operator==(const AddrKey&) const = default;

    static std::optional<AddrKey> From(const sockaddr_storage& ss, socklen_t len)
    {
        AddrKey k;
        if (ss.ss_family == AF_INET && len >= sizeof(sockaddr_in))
        {
            sockaddr_in in;
            std::memcpy(&in, &ss, sizeof(in));
            k.family = AF_INET;
            k.port = in.sin_port;
            std::memcpy(k.ip.data(), &in.sin_addr, 4);
            return k;
        }
        if (ss.ss_family == AF_INET6 && len >= sizeof(sockaddr_in6))
        {
            sockaddr_in6 in6;
            std::memcpy(&in6, &ss, sizeof(in6));
            k.family = AF_INET6;
            k.port = in6.sin6_port;
            std::memcpy(k.ip.data(), &in6.sin6_addr, 16);
            return k;
        }
        return std::nullopt;
    }
};

// 每个数据报都要查一次表，所以哈希要便宜：键只有 20 字节，两次 64 位乘法混合就够，不用通用的字节哈希
// （std::hash<string_view> 在压测里占服务端用户态指令的 5%）。带随机种子：FlatHashMap 没有洪泛防护，
// 键来自网络；表里只有通过票据的来源，种子是便宜的保险。
struct AddrKeyHash
{
    std::uint64_t seed = 0;

    std::size_t operator()(const AddrKey& k) const noexcept
    {
        std::uint64_t a, b;
        std::memcpy(&a, k.ip.data(), 8);
        std::memcpy(&b, k.ip.data() + 8, 8);
        std::uint64_t x = (a ^ seed) * 0x9E3779B97F4A7C15ull;
        x ^= (b + ((static_cast<std::uint64_t>(k.port) << 16) | k.family)) * 0xC2B2AE3D27D4EB4Full;
        x ^= x >> 32;
        x *= 0xD6E8FEB86659FD93ull;
        x ^= x >> 29;
        return static_cast<std::size_t>(x);
    }
};

std::uint64_t RandomSeed()
{
    std::random_device rd;
    return (static_cast<std::uint64_t>(rd()) << 32) | rd();
}
static_assert(sizeof(AddrKey) == 20, "AddrKeyHash 假定 ip 数组之前是 4 字节（family 与 port）");

} // namespace

struct KcpServer::Impl
{
    struct Shard;

    Impl(LoopSource s, Endpoint ep, KcpServerOptions o, IConnectionHandler& h);

    LoopSource src;
    Endpoint endpoint;
    KcpServerOptions options;
    IConnectionHandler& handler;
    TicketTable tickets;
    // Start 完成后不增减 shard；全部 socket 建好前不放行 Hello，避免扩组改变已有会话的四元组归属。
    std::vector<std::unique_ptr<Shard>> shards;
    std::atomic<bool> accepting{false};
    // 启动期间、每个尚在接纳的 shard、每个存活会话各占一份；最后一份归还后才能安全缩掉 reuseport 组。
    std::atomic<std::size_t> lifecycle_refs{0};
    std::atomic<std::size_t> closing_sockets{0};
    std::atomic<bool> drained{false};

    bool Drained() const { return drained.load(std::memory_order_acquire); }
    void ReleaseLifecycle();
    void Rollback();

    // 在 loop 线程的回调里销毁 KcpServer 时的收尾判据（~KcpServer；每 1ms 被 ReleaseWhen 调一次）：
    // 先等全部会话回收完（Drained），然后给每个 shard 的 loop 投一个清理任务，全部跑完才算完。
    // 清理任务只碰 Shard，完成计数在共享的原子量里；Impl 由 ReleaseWhen 持有到这里返回 true。
    struct Reap
    {
        Impl* impl;
        std::shared_ptr<std::atomic<std::size_t>> cleanup_left = std::make_shared<std::atomic<std::size_t>>(0);
        bool cleanup_posted = false;

        bool operator()();
    };
};

struct KcpServer::Impl::Shard final : IDatagramHandler, KcpConnection::Owner
{
    Shard(Impl& s, EventLoop& l)
        : server(s)
        , loop(&l)
        , by_addr(0, AddrKeyHash{RandomSeed()})
    {
    }

    struct Session
    {
        KcpConnection* conn;
        AddrKey key;
    };

    Impl& server;
    EventLoop* loop;
    // 以下只在所属 loop 线程访问。
    std::unique_ptr<UdpSocket> socket;
    FlatHashMap<AddrKey, std::size_t, AddrKeyHash> by_addr; // → sessions 下标
    std::vector<Session> sessions;
    std::vector<KcpConnection*> active; // 要 Tick 的会话（有事可做的），静止的不在里面；tick_index 是它在这里的下标
    EventLoop::TimerId tick_timer = 0;
    EventLoop::HookId hook = 0;
    bool accepting = false;

    // 过载时每秒可能有成千上万个 Hello 被拒，日志限频。
    EventLoop::Clock::time_point last_reject_log{};
    std::uint64_t suppressed_rejects = 0;

    // 任意线程：bind（失败的 errno 直接返回）。成功后 accepting 置位——StopAccepting 在登记之前就到达时要能归还本 shard 的那份生命周期。
    int Prepare(const Endpoint& local);
    // loop 线程：把 socket 登记进 loop 并挂停机钩子。登记之前已经被停了（accepting 已被 StopAccepting 清掉）就只关 socket。
    void AttachOnLoop();
    void StopAccepting();
    void CloseAll();
    void Cleanup();
    void ArmTick();
    void TickAll();
    void RemoveActive(std::size_t i);
    bool ShouldLogReject();
    void Reply(const sockaddr_storage& to, socklen_t to_len, const kcp::Control& c);
    void HandleHello(const sockaddr_storage& src, socklen_t len, const AddrKey& key, const kcp::Packet& p);
    void UnknownSource(const sockaddr_storage& src, socklen_t len, const kcp::Packet& p);

    void OnDatagram(const sockaddr_storage& src, socklen_t len, std::span<const std::byte> data) override;
    void OnConnectionDetached(KcpConnection& conn) noexcept override;
    void OnConnectionWake(KcpConnection& conn) noexcept override;
};

KcpServer::Impl::Impl(LoopSource s, Endpoint ep, KcpServerOptions o, IConnectionHandler& h)
    : src(s)
    , endpoint(std::move(ep))
    , options(std::move(o))
    , handler(h)
    , tickets(options.max_pending_tickets)
{
}

void KcpServer::Impl::ReleaseLifecycle()
{
    if (lifecycle_refs.fetch_sub(1, std::memory_order_acq_rel) != 1)
        return;
    // 先关空 shard 会改变 SO_REUSEPORT 的四元组分配，活着的会话就会落到错误的 loop；必须全部排空后一起关。
    closing_sockets.store(shards.size(), std::memory_order_relaxed);
    for (const auto& shard : shards)
    {
        auto close = [this, s = shard.get()]
        {
            s->socket->Close();
            // MPSC 的不同生产者不保证全局 FIFO；等关 socket 的任务执行完再允许析构，不能只等它们入队。
            if (closing_sockets.fetch_sub(1, std::memory_order_acq_rel) == 1)
                drained.store(true, std::memory_order_release);
        };
        if (shard->loop->InLoopThread())
            close();
        else
            shard->loop->Post(std::move(close));
    }
}

void KcpServer::Impl::Rollback()
{
    // Start 只在全部 shard 都 bind 成功之后才把登记投给 loop，所以失败时还没有任何东西登记进 loop：直接销毁（socket 析构关 fd）。
    shards.clear();
    lifecycle_refs.store(0, std::memory_order_relaxed);
    drained.store(false, std::memory_order_relaxed);
}

int KcpServer::Impl::Shard::Prepare(const Endpoint& local)
{
    if (!loop->accepting() || !server.src.Running())
        return ESHUTDOWN;
    if (const int e = UdpSocket::PrepareServer(*loop, local, server.options.kcp, *this, socket, server.options.reuse_port);
        e != 0)
        return e;
    accepting = true;
    return 0;
}

void KcpServer::Impl::Shard::AttachOnLoop()
{
    if (!accepting)
    {
        socket->Close(); // 登记之前就被停了：StopAccepting 已经归还了本 shard 的生命周期
        return;
    }
    if (const int e = socket->Attach(); e != 0)
    {
        // 登记失败是可恢复的资源耗尽（ENOSPC / ENOMEM）；bind 已经成功，这里没有调用方可以返回错误，记日志并让出这个 shard。
        LOG_ERROR("KcpServer 登记 socket 失败 endpoint={} errno={}", socket->local().ToString(), e);
        accepting = false;
        socket->Close();
        server.ReleaseLifecycle();
        return;
    }
    // socket 要留到全部 shard 排空：优雅关闭仍需收 ack、发 Close，提前缩组也会破坏四元组亲和。
    hook = loop->AddShutdownHook(
        [this]
        {
            hook = 0;
            server.accepting.store(false, std::memory_order_release);
            StopAccepting();
        });
}

void KcpServer::Impl::Shard::StopAccepting()
{
    if (accepting)
    {
        accepting = false;
        if (hook != 0)
        {
            loop->RemoveShutdownHook(hook);
            hook = 0;
        }
        server.ReleaseLifecycle();
    }
}

void KcpServer::Impl::Shard::Cleanup()
{
    if (hook != 0)
        loop->RemoveShutdownHook(hook);
    hook = 0;
    if (tick_timer != 0)
        loop->Cancel(tick_timer);
    tick_timer = 0;
    if (socket)
        socket->Close();
}

void KcpServer::Impl::Shard::CloseAll()
{
    StopAccepting();
    // Close 只是标记并排进回收列表，不会摘表，所以遍历期间 sessions 不变。
    for (const Session& s : sessions)
        s.conn->Close();
}

bool KcpServer::Impl::Shard::ShouldLogReject()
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

void KcpServer::Impl::Shard::Reply(const sockaddr_storage& to, socklen_t to_len, const kcp::Control& c)
{
    (void)socket->Send({}, c.view(), &to, to_len); // 失败（缓冲满）就丢：对端会重发
}

// ---- 收 ----

void KcpServer::Impl::Shard::OnDatagram(const sockaddr_storage& src, socklen_t len, std::span<const std::byte> data)
{
    LoopStats& st = loop->stats();
    const auto packet = kcp::Parse(data);
    const auto key = AddrKey::From(src, len);
    if (!packet || !key)
    {
        LoopStats::Bump(st.datagrams_dropped);
        return;
    }
    if (packet->type == kcp::PacketType::Hello)
    {
        HandleHello(src, len, *key, *packet);
        return;
    }
    const auto it = by_addr.find(*key);
    if (it == by_addr.end())
    {
        UnknownSource(src, len, *packet);
        return;
    }
    sessions[it->second].conn->OnPacket(*packet);
}

// 没有会话的来源发来数据：丢掉。Data / Ping 回一个 Close，让重启前的客户端立刻知道会话没了，
// 而不是等心跳超时。Close 比触发它的包小，不会被用来放大流量。
void KcpServer::Impl::Shard::UnknownSource(const sockaddr_storage& src, socklen_t len, const kcp::Packet& p)
{
    LoopStats::Bump(loop->stats().datagrams_dropped);
    std::uint32_t conv = 0;
    if (p.type == kcp::PacketType::Data)
        conv = kcp::PeekKcpConv(p.body);
    else if (p.type == kcp::PacketType::Ping)
        conv = p.conv;
    if (conv != 0)
        Reply(src, len, kcp::EncodeClose(conv, static_cast<std::uint8_t>(CloseReason::PeerClosed)));
}

void KcpServer::Impl::Shard::HandleHello(const sockaddr_storage& src,
                                   socklen_t len,
                                   const AddrKey& key,
                                   const kcp::Packet& p)
{
    LoopStats& st = loop->stats();
    // 同一来源已经有会话：Hello 是客户端没收到 Accept 的重传，重发 Accept（幂等）。conv 不同的不理。
    if (const auto it = by_addr.find(key); it != by_addr.end())
    {
        KcpConnection* c = sessions[it->second].conn;
        if (c->conv() == p.conv && !c->closed())
            Reply(src, len, kcp::EncodeAccept(c->conv()));
        else
            LoopStats::Bump(st.datagrams_dropped);
        return;
    }
    if (!accepting || !server.accepting.load(std::memory_order_acquire))
    {
        Reply(src, len, kcp::EncodeReject(kcp::RejectReason::Stopping));
        return;
    }
    if (p.version != kcp::kVersion)
    {
        Reply(src, len, kcp::EncodeReject(kcp::RejectReason::Version));
        return;
    }

    PeerInfo info;
    info.endpoint = sock::FromSockaddr(src, len, Endpoint::Kind::Udp);
    if (server.options.accept_filter && !server.options.accept_filter(info))
    {
        LoopStats::Bump(st.rejected_filter);
        Reply(src, len, kcp::EncodeReject(kcp::RejectReason::Filtered));
        return;
    }

    // 先占名额再验票据：连接表满时不消耗票据，客户端稍后还能用同一张重试。
    // 验票失败再归还（同一线程，没人看得到中间态）。
    if (!loop->table().TryReserve())
    {
        LoopStats::Bump(st.rejected_full);
        if (ShouldLogReject())
            LOG_WARN("连接表已满，拒绝新会话 endpoint={}（此前被限频略去 {} 条）",
                     socket->local().ToString(),
                     std::exchange(suppressed_rejects, 0));
        Reply(src, len, kcp::EncodeReject(kcp::RejectReason::Busy));
        return;
    }
    if (!server.tickets.Consume(p.conv, p.token))
    {
        loop->table().Unreserve();
        LoopStats::Bump(st.rejected_ticket);
        Reply(src, len, kcp::EncodeReject(kcp::RejectReason::Ticket));
        return;
    }

    KcpConnection* c = KcpConnection::Create(
        *loop, *socket, &src, len, p.conv, std::move(info), server.handler, *this, server.options.connection, server.options.kcp);
    if (c == nullptr)
    {
        loop->table().Unreserve(); // KCP 建不出来（内存不足）：票据已用掉，客户端要换一张
        LoopStats::Bump(st.rejected_resource);
        Reply(src, len, kcp::EncodeReject(kcp::RejectReason::Busy));
        return;
    }
    c->owner_index = sessions.size();
    sessions.push_back({c, key});
    by_addr.emplace(key, c->owner_index);
    server.lifecycle_refs.fetch_add(1, std::memory_order_relaxed);
    // Accept 先于 OnConnected 发出：OnConnected 里就能 Send，数据排在 Accept 之后，客户端不会先收到数据。
    Reply(src, len, kcp::EncodeAccept(p.conv));
    LoopStats::Bump(st.accepted); // 先计数再回调：别的线程看到 OnConnected 时，accepted 一定已经到位
    c->Establish();
}

// ---- 摘表（会话回收前，由 NotifyClosed 触发）----

void KcpServer::Impl::Shard::OnConnectionDetached(KcpConnection& conn) noexcept
{
    if (conn.ticking())
        RemoveActive(conn.tick_index); // 关了但还没被 TickAll 清走：回收前必须摘掉，否则活跃表里是悬空指针
    const std::size_t i = conn.owner_index;
    by_addr.erase(sessions[i].key);
    if (i + 1 != sessions.size())
    {
        sessions[i] = sessions.back();
        sessions[i].conn->owner_index = i;
        by_addr[sessions[i].key] = i;
    }
    sessions.pop_back();
    server.ReleaseLifecycle();
}

// ---- 定时推进 ----

void KcpServer::Impl::Shard::ArmTick()
{
    if (tick_timer != 0)
        return;
    tick_timer = loop->RunAfter(std::chrono::milliseconds(server.options.kcp.interval_ms),
                                [this]
                                {
                                    tick_timer = 0;
                                    TickAll();
                                });
}

void KcpServer::Impl::Shard::OnConnectionWake(KcpConnection& conn) noexcept
{
    conn.tick_index = active.size();
    active.push_back(&conn);
    ArmTick();
}

void KcpServer::Impl::Shard::RemoveActive(std::size_t i)
{
    KcpConnection* last = active.back();
    active.pop_back();
    if (i < active.size())
    {
        active[i] = last;
        last->tick_index = i;
    }
}

// 只走活跃的会话（有事可做的）；静止的不在表里，空闲会话不占 CPU。没有活跃会话就不再装定时器，下一次唤醒时再装。
// Tick 里的关闭只标记、不摘表（摘表在回收阶段）；回调里可能唤醒别的会话（push_back），所以按下标遍历、每轮重读大小，
// 新加的在本轮就会被走到。
void KcpServer::Impl::Shard::TickAll()
{
    const std::uint32_t now = KcpNowMs();
    for (std::size_t i = 0; i < active.size();)
    {
        if (active[i]->Tick(now))
            ++i;
        else
            RemoveActive(i); // 换上来的那个还没 Tick 过，下标不动
    }
    if (!active.empty())
        ArmTick();
}

// ---- 对外 ----

KcpServer::KcpServer(EventLoop& base,
                       const KcpEndpoint& endpoint,
                       KcpServerOptions options,
                       IConnectionHandler& handler,
                       EventLoopGroup* workers)
    : endpoint_(endpoint.endpoint())
    , impl_(std::make_shared<Impl>(LoopSource::Of(base, workers), endpoint.endpoint(), std::move(options), handler))
{
}

bool KcpServer::Impl::Reap::operator()()
{
    if (!cleanup_posted)
    {
        if (!impl->Drained())
            return false;
        cleanup_posted = true;
        cleanup_left->store(impl->shards.size(), std::memory_order_relaxed);
        for (const auto& shard : impl->shards)
            shard->loop->Post(
                [s = shard.get(), left = cleanup_left]
                {
                    s->Cleanup();
                    left->fetch_sub(1, std::memory_order_acq_rel);
                });
        return false;
    }
    return cleanup_left->load(std::memory_order_acquire) == 0;
}

KcpServer::~KcpServer()
{
    Impl& m = *impl_;
    if (m.shards.empty() || !m.src.Running())
        return; // 没 Start 过；或 loop 已 Shutdown：会话早已回收，停机钩子也处理过了
    m.accepting.store(false, std::memory_order_release);
    for (const auto& shard : m.shards)
    {
        if (!shard->loop->RunningInThisThread())
            continue;
        // 在某个 shard 的 loop 线程的回调里销毁：不能等自己（会话回收与 OnClosed 要等本线程回到 loop），
        // 回调栈随后还要回到 Shard / 连接里。交给 loop 推迟销毁：每个 loop 上先关会话（本 loop 的排在当前回调之后），
        // 再等全部回收、各 loop 清理完才释放。
        EventLoop* self = shard->loop;
        for (const auto& s : m.shards)
            s->loop->Post([impl = impl_, sp = s.get()] { sp->CloseAll(); });
        ReleaseWhen(*self, std::move(impl_), Impl::Reap{&m});
        return;
    }
    // 每个 loop 都先同步停收、关会话；排空前 Shard 不能销毁（连接的 Owner、定时器都指向它）。
    for (const auto& shard : m.shards)
        (void)shard->loop->CallSync(
            [&shard]
            {
                shard->CloseAll();
                return 0;
            });
    for (int i = 0; i < 5000 && !m.Drained(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    // 排空后仍可能挂着最后一次 Tick 的定时器与关 socket 的任务；各 loop 的同步清理也为这些任务设一道栅栏。
    for (const auto& shard : m.shards)
        (void)shard->loop->CallSync(
            [&shard]
            {
                shard->Cleanup();
                return 0;
            });
}

int KcpServer::Start()
{
    Impl& m = *impl_;
    if (!m.options.kcp.Valid())
        return EINVAL;
    if (!m.src.Running())
    {
        if (m.src.Stopping())
            return ESHUTDOWN;
        LOG_FATAL("KcpServer::Start 之前 workers（EventLoopGroup）必须已 Start() 成功 endpoint={}", m.endpoint.ToString());
    }
    if (!m.shards.empty())
        LOG_FATAL("KcpServer 重复 Start endpoint={}", m.endpoint.ToString());

    if (m.options.reuse_port)
    {
        for (std::size_t i = 0; i < m.src.IoLoopCount(); ++i)
            m.shards.push_back(std::make_unique<Impl::Shard>(m, m.src.IoLoopAt(i)));
    }
    else
        m.shards.push_back(std::make_unique<Impl::Shard>(m, m.src.PickIoLoop()));

    m.lifecycle_refs.store(m.shards.size() + 1, std::memory_order_relaxed);
    Endpoint local = m.endpoint;
    for (const auto& shard : m.shards)
    {
        // 首个 socket 填回端口 0 的实际地址，后续全部绑定该地址；bind 在调用线程里做完，失败的 errno 直接返回。
        // 此时共享闸门仍关闭，不能产生会话。
        if (const int rc = shard->Prepare(local); rc != 0)
        {
            m.Rollback();
            return rc;
        }
        local = shard->socket->local();
    }
    if (!m.src.Running())
    {
        m.Rollback();
        return ESHUTDOWN;
    }
    endpoint_ = local;
    // 全部 bind 成功才登记：此前到达的数据报在各 socket 的内核缓冲里排着，登记之后才被读。
    for (const auto& shard : m.shards)
        shard->loop->Post([s = shard.get()] { s->AttachOnLoop(); });
    m.accepting.store(true, std::memory_order_release);
    m.ReleaseLifecycle();
    return 0;
}

void KcpServer::Stop()
{
    Impl& m = *impl_;
    m.accepting.store(false, std::memory_order_release);
    for (const auto& shard : m.shards)
        shard->loop->Post([s = shard.get()] { s->StopAccepting(); });
}

KcpEndpoint KcpServer::local_endpoint() const
{
    // endpoint_ 由构造时的 KcpEndpoint 而来，绑定后只是填上实际端口，种类不会变，所以转换一定成功。
    return *KcpEndpoint::From(endpoint_);
}

std::optional<KcpTicket> KcpServer::IssueTicket(std::chrono::milliseconds ttl) { return impl_->tickets.Issue(ttl); }

bool KcpServer::AddTicket(const KcpTicket& ticket, std::chrono::milliseconds ttl)
{
    return impl_->tickets.Add(ticket, ttl);
}

std::size_t KcpServer::pending_tickets() const { return impl_->tickets.size(); }

} // namespace breeze
