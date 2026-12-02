// 折腾：有流量时反复创建 / 停止 / 销毁服务端与客户端，从多个线程、在回调里、在停机途中。
// 断言本身很少（OnClosed 与 OnConnected 配对、每条连接的事件顺序、停机不挂死、没有 fd / 线程泄漏）；真正抓问题的是 asan / tsan：
// 这类路径上出过 use-after-free（StreamListener 跨 loop 的 Adopt 任务捕获了裸 this，见 docs/网络库设计.md §13.12）。
//
// 环境变量 NET_CHAOS_SCALE=<整数> 把每个用例的轮数乘上去，用来做长时间浸泡。无测试框架依赖：失败即 abort。

#include <poll.h>
#include <sys/socket.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "base/net/codec/length_prefix_codec.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/tcp/tcp_client.h"
#include "base/net/tcp/tcp_server.h"
#include "base/net/testing/net_test_util.h"
#include "base/net/uds/uds_server.h"

using namespace breeze;
using namespace breeze::testing;

namespace
{

constexpr std::size_t kMaxFrame = 1 << 20;

int Scale()
{
    static const int s = [] {
        const char* e = std::getenv("NET_CHAOS_SCALE");
        const int v = e != nullptr ? std::atoi(e) : 1;
        return v > 0 ? v : 1;
    }();
    return s;
}

// 线程各一个的廉价随机数。
struct Rng
{
    std::uint32_t s;
    explicit Rng(std::uint32_t seed)
        : s(seed * 2654435761u + 1u)
    {
    }
    std::uint32_t Next()
    {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
    void SleepUpTo(std::uint32_t max_us)
    {
        if (max_us > 0)
            std::this_thread::sleep_for(std::chrono::microseconds(Next() % max_us));
    }
};

// 容忍失败的原始客户端：连不上、被对端关、被拒绝都不算错（服务端随时可能正在销毁）。返回是否连上过。
bool TryRoundTrips(const Endpoint& ep, int msgs, bool reset_on_close)
{
    UniqueFd fd;
    if (sock::CreateStreamSocket(ep, fd) != 0)
        return false;
    const int rc = sock::Connect(fd.get(), ep);
    if (rc != 0 && rc != EINPROGRESS)
        return false;
    pollfd p{fd.get(), POLLOUT, 0};
    if (::poll(&p, 1, 300) != 1 || sock::GetSocketError(fd.get()) != 0)
        return false;
    const auto frame = TestClient::Frame("ping");
    for (int i = 0; i < msgs; ++i)
    {
        if (::send(fd.get(), frame.data(), frame.size(), MSG_NOSIGNAL) < 0)
            break;
        pollfd r{fd.get(), POLLIN, 0};
        if (::poll(&r, 1, 50) == 1)
        {
            char buf[256];
            if (::recv(fd.get(), buf, sizeof(buf), 0) <= 0)
                break;
        }
    }
    if (reset_on_close)
    {
        const linger lg{1, 0};
        (void)::setsockopt(fd.get(), SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    }
    return true; // fd 随作用域关闭
}

// 每条连接的事件序列合法、所有连接都关了：服务端销毁不会让已建立的连接悬空。
void CheckAllClosed(EventRecorder& rec, EventLoopGroup& group)
{
    CHECK(WaitUntil([&] { return rec.closed_count() == rec.connected_count(); }, 15s));
    rec.CheckInvariants();
    CHECK(group.GetStats().connections == 0);
}

// ---- 1. 服务端：客户端还在连、在发的时候销毁；TCP 与 UDS ----
void RunServerChurn(bool uds)
{
    const LeakCheck leak;
    TempDir dir;
    EventRecorder rec;
    rec.on_message = Echo;
    LengthPrefixCodecFactory factory(kMaxFrame);
    StartedGroup group(EventLoopGroupOptions{3, 512});
    const int rounds = 60 * Scale();
    for (int round = 0; round < rounds; ++round)
    {
        std::unique_ptr<IServer> server;
        if (uds)
        {
            const auto ep = UdsEndpoint::From(dir.Unix("chaos-" + std::to_string(round % 4) + ".sock"));
            CHECK(ep.has_value());
            server = std::make_unique<UdsServer>(group.LoopAt(0), *ep, UdsServerOptions{}, rec, factory, &group);
        }
        else
        {
            server = std::make_unique<TcpServer>(
                group.LoopAt(0), *TcpEndpoint::Make("127.0.0.1", 0), TcpServerOptions{}, rec, factory, &group);
        }
        CHECK(server->Start() == 0);
        const Endpoint ep = server->endpoint();

        std::atomic<bool> go{true};
        std::vector<std::thread> clients;
        for (int t = 0; t < 6; ++t)
            clients.emplace_back(
                [&, t]
                {
                    Rng rng(static_cast<std::uint32_t>(round * 16 + t));
                    while (go.load(std::memory_order_relaxed))
                        (void)TryRoundTrips(ep, 1 + static_cast<int>(rng.Next() % 3), rng.Next() % 4 == 0);
                });
        Rng main_rng(static_cast<std::uint32_t>(round));
        main_rng.SleepUpTo(3000);
        server.reset(); // 此时还有连接在 accept、在分发、在发送
        go = false;
        for (auto& c : clients)
            c.join();
    }
    group.Shutdown(3s);
    CheckAllClosed(rec, group);
}

void TestServerChurnUnderTraffic()
{
    RunServerChurn(false);
    RunServerChurn(true);
}

// ---- 2. 客户端：多个线程各自反复创建、启动、发送、停止再启动、销毁 ----
void TestClientChurnUnderTraffic()
{
    const LeakCheck leak;
    EventRecorder srv;
    srv.on_message = Echo;
    EventRecorder cli; // 所有客户端共用，EventRecorder 是线程安全的
    LengthPrefixCodecFactory factory(kMaxFrame);
    StartedGroup group(EventLoopGroupOptions{3, 1024});
    TcpServer server(group.LoopAt(0), *TcpEndpoint::Make("127.0.0.1", 0), TcpServerOptions{}, srv, factory, &group);
    CHECK(server.Start() == 0);
    const TcpEndpoint peer = server.local_endpoint();

    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t)
        threads.emplace_back(
            [&, t]
            {
                Rng rng(static_cast<std::uint32_t>(t + 100));
                for (int i = 0; i < 80 * Scale(); ++i)
                {
                    EventLoop& loop = group.LoopAt(static_cast<std::size_t>(t) % group.size());
                    auto c = std::make_unique<TcpClient>(
                        loop, peer, TcpClientOptions{}, ReconnectPolicy{5ms, 20ms, 2.0, 0.0}, cli, factory);
                    CHECK(c->Start() == 0);
                    for (int k = 0; k < 6; ++k)
                    {
                        (void)c->Send(Buf("x"));
                        rng.SleepUpTo(2000);
                        if (k == 2 && (rng.Next() & 1) != 0)
                        {
                            c->Stop(); // 先停再启：旧连接的 OnClosed 先于新连接的 OnConnected
                            CHECK(c->Start() == 0);
                        }
                    }
                    if (rng.Next() % 5 == 0)
                        c->Stop();
                    c.reset(); // 从非 loop 线程销毁：同步保证，返回后不再有回调进 cli
                }
            });
    for (auto& th : threads)
        th.join();
    CHECK(WaitUntil([&] { return srv.closed_count() == srv.connected_count(); }, 15s));
    srv.CheckInvariants();
    group.Shutdown(3s);
    CheckAllClosed(cli, group);
}

// ---- 3. 在自己的回调里销毁客户端（交给 loop 推迟销毁的那条路径） ----
struct SelfDestroying
{
    std::unique_ptr<TcpClient> client;
    EventRecorder rec;
    std::atomic<bool> destroyed{false};
};

void TestDestroyClientInsideItsOwnCallbacks()
{
    const LeakCheck leak;
    LengthPrefixCodecFactory factory(kMaxFrame);
    std::vector<std::unique_ptr<SelfDestroying>> holders; // 声明在 group 之前：group 先销毁，handler 活得比 loop 久
    EventRecorder srv;
    StartedGroup group(EventLoopGroupOptions{2, 512});
    TcpServer server(group.LoopAt(0), *TcpEndpoint::Make("127.0.0.1", 0), TcpServerOptions{}, srv, factory, &group);
    CHECK(server.Start() == 0);
    const TcpEndpoint peer = server.local_endpoint();
    std::atomic<int> mode{0};
    // 服务端：模式 2 里连上就关，其余回显。
    srv.on_connected = [&](IConnection& c)
    {
        if (mode.load() == 2)
            c.Close();
    };
    srv.on_message = Echo;

    const int rounds = 150 * Scale();
    for (int i = 0; i < rounds; ++i)
    {
        const int m = i % 3; // 0 = OnConnected 里销毁，1 = OnMessage 里销毁，2 = OnClosed 里销毁
        mode = m;
        auto h = std::make_unique<SelfDestroying>();
        SelfDestroying* raw = h.get();
        auto destroy = [raw]
        {
            raw->client.reset();
            raw->destroyed = true;
        };
        if (m == 0)
            h->rec.on_connected = [destroy](IConnection&) { destroy(); };
        else if (m == 1)
        {
            h->rec.on_connected = [](IConnection& c) { (void)c.Send(Buf("hi")); };
            h->rec.on_message = [destroy](IConnection&, std::string_view) { destroy(); };
        }
        else
            h->rec.on_closed = [destroy](IConnection&, CloseReason) { destroy(); };
        h->client = std::make_unique<TcpClient>(
            group.LoopAt(static_cast<std::size_t>(i) % group.size()),
            peer,
            TcpClientOptions{},
            ReconnectPolicy{5ms, 20ms, 2.0, 0.0},
            h->rec,
            factory);
        CHECK(h->client->Start() == 0);
        CHECK(WaitUntil([&] { return raw->destroyed.load(); }, 5s));
        CHECK(WaitUntil([&] { return raw->rec.closed_count() >= 1; }, 5s)); // 销毁之后被关掉的连接的 OnClosed 仍然回调
        holders.push_back(std::move(h));
    }
    group.Shutdown(3s);
    for (auto& h : holders)
        h->rec.CheckInvariants();
}

// ---- 4. 有流量时停机：反复建一个 group，在随机时刻 Shutdown ----
void TestGroupShutdownUnderLoad()
{
    const int rounds = 25 * Scale();
    for (int round = 0; round < rounds; ++round)
    {
        const LeakCheck leak;
        EventRecorder srv;
        srv.on_message = Echo;
        EventRecorder cli;
        LengthPrefixCodecFactory factory(kMaxFrame);
        std::vector<std::unique_ptr<TcpClient>> clients;
        StartedGroup group(EventLoopGroupOptions{2, 512});
        TcpServer server(group.LoopAt(0), *TcpEndpoint::Make("127.0.0.1", 0), TcpServerOptions{}, srv, factory, &group);
        CHECK(server.Start() == 0);
        const TcpEndpoint peer = server.local_endpoint();
        for (int i = 0; i < 8; ++i)
        {
            clients.push_back(std::make_unique<TcpClient>(
                group.LoopAt(static_cast<std::size_t>(i) % group.size()),
                peer,
                TcpClientOptions{},
                ReconnectPolicy{5ms, 20ms, 2.0, 0.0},
                cli,
                factory));
            CHECK(clients.back()->Start() == 0);
        }
        std::atomic<bool> stop{false};
        std::vector<std::thread> senders;
        for (int t = 0; t < 3; ++t)
            senders.emplace_back(
                [&]
                {
                    while (!stop.load(std::memory_order_relaxed))
                    {
                        for (auto& c : clients)
                            (void)c->Send(Buf("data")); // 停机之后返回 Closed，不崩
                        std::this_thread::sleep_for(500us); // 持续有 Send 在飞，但不是把 loop 淹没
                    }
                });
        Rng rng(static_cast<std::uint32_t>(round + 7));
        std::this_thread::sleep_for(std::chrono::milliseconds(5 + rng.Next() % 20));
        const auto t0 = std::chrono::steady_clock::now();
        group.Shutdown(1s);
        const auto took = std::chrono::steady_clock::now() - t0;
        if (std::getenv("NET_CHAOS_VERBOSE") != nullptr)
            std::fprintf(stderr, "round %d: Shutdown(1s) took %lld ms\n", round,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(took).count()));
        CHECK(took < 15s); // 不挂死：优雅期 1s + 强关后最多再等 2s，sanitizer 加压下放宽
        stop = true;
        for (auto& th : senders)
            th.join();
        clients.clear(); // 停机之后销毁：不再碰 loop
        CHECK(srv.closed_count() == srv.connected_count());
        srv.CheckInvariants();
        cli.CheckInvariants();
    }
}

} // namespace

int main()
{
    TestServerChurnUnderTraffic();
    TestClientChurnUnderTraffic();
    TestDestroyClientInsideItsOwnCallbacks();
    TestGroupShutdownUnderLoad();
    std::puts("net_chaos_test: ok");
    return 0;
}
