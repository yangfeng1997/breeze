// muduo 式的单 loop 用法：EventLoop 由用户自己持有并在自己的线程里驱动（driven_by_caller），TcpServer / TcpClient 接收 EventLoop&。
// 覆盖：Start 在 Run 之前调用、服务端与客户端共用一个 loop（连接有可以跨线程 Send 的句柄）、base 加 workers 的分发、
// EventLoop::Shutdown 的 loop 内排空（优雅关闭与到期强关）、Start 失败的 errno。
// 无测试框架依赖：失败即 abort。

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

#include "base/net/codec/length_prefix_codec.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/tcp/tcp_client.h"
#include "base/net/tcp/tcp_server.h"
#include "base/net/testing/net_test_util.h"

using namespace breeze;
using namespace breeze::testing;
using namespace std::chrono_literals;

namespace
{

constexpr std::size_t kMaxFrame = 1 << 20;

TcpEndpoint LoopbackAnyPort() { return *TcpEndpoint::Make("127.0.0.1", 0); }

EventLoopOptions Driven()
{
    EventLoopOptions o;
    o.driven_by_caller = true;
    return o;
}

// 在本线程里驱动 loop，直到 pred 成立（或超时）。
template <typename Pred>
bool Pump(EventLoop& loop, Pred pred, std::chrono::milliseconds timeout = 10s)
{
    const auto deadline = EventLoop::Clock::now() + timeout;
    while (!pred())
    {
        if (EventLoop::Clock::now() > deadline)
            return false;
        loop.RunOnce(5);
    }
    return true;
}

// 服务端与客户端共用一个 loop，全在本线程里：Start 在 Run 之前调用，回显走通，连接的句柄在注册表里解析得到。
void TestSingleLoopEchoOnOneThread()
{
    const LeakCheck leak;
    EventRecorder srv;
    EventRecorder cli;
    LengthPrefixCodecFactory factory(kMaxFrame);
    srv.on_message = Echo;
    cli.on_connected = [](IConnection& c) { (void)c.Send(Buf("ping")); };

    EventLoop loop;
    CHECK(loop.Init(Driven()) == 0);
    TcpServer server(loop, LoopbackAnyPort(), {}, srv, factory);
    CHECK(server.Start() == 0); // loop 还没开始运行：以前要等一个不存在的线程
    TcpClient client(loop, server.local_endpoint(), {}, ReconnectPolicy{}, cli, factory);
    CHECK(client.Start() == 0);

    CHECK(Pump(loop, [&] { return cli.message_count() >= 1; }));
    CHECK(cli.payloads()[0] == "ping");

    // 两端的连接都在这个 loop 上，句柄的 group 位就是它的注册表编号，loop 下标恒为 0。
    const ConnectionHandle sh = srv.WaitConnected(0);
    const ConnectionHandle ch = cli.WaitConnected(0);
    CHECK(sh.valid() && sh.group() == loop.MakeHandle(0, 0).group() && sh.loop() == 0);
    CHECK(ch.valid() && ch.group() == sh.group());
    CHECK(client.handle() == ch);

    // 别的线程经句柄发送：投递到 loop 线程，本线程继续驱动就能收到。
    std::thread t([&] { CHECK(sh.Send(Buf("from-other-thread")) == SendResult::Ok); });
    CHECK(Pump(loop, [&] { return cli.message_count() >= 2; }));
    t.join();
    CHECK(cli.payloads()[1] == "from-other-thread");

    // loop 内排空：Shutdown 只投递，Run 返回时两端的连接都已优雅关闭并回调了 OnClosed。
    loop.Shutdown(2s);
    loop.Run();
    CHECK(srv.closed_count() == 1 && cli.closed_count() == 1);
    srv.CheckInvariants();
    cli.CheckInvariants();
    CHECK(loop.table().Live() == 0);
}

// Run 返回之后句柄不再解析：连接还活着（没有 Shutdown，直接 Quit）时 Send 也要返回 Closed，不能入队了假装发出去。
void TestSendAfterRunReturnsIsClosed()
{
    const LeakCheck leak;
    EventRecorder srv;
    EventRecorder cli;
    LengthPrefixCodecFactory factory(kMaxFrame);
    EventLoop loop;
    CHECK(loop.Init(Driven()) == 0);
    TcpServer server(loop, LoopbackAnyPort(), {}, srv, factory);
    CHECK(server.Start() == 0);
    TcpClient client(loop, server.local_endpoint(), {}, ReconnectPolicy{}, cli, factory);
    CHECK(client.Start() == 0);
    CHECK(Pump(loop, [&] { return srv.connected_count() == 1 && cli.connected_count() == 1; }));
    const ConnectionHandle sh = srv.WaitConnected(0);
    CHECK(sh.Send(Buf("while-running")) == SendResult::Ok);

    loop.Quit();
    loop.Run(); // 返回时两端的连接都还活着
    CHECK(loop.table().Live() == 2);
    CHECK(sh.Send(Buf("after-run")) == SendResult::Closed);
}

// base 加 workers：acceptor 在 base 上（跑在自己的线程里），新连接分发到 workers 的 loop，不在 base 上。
void TestBaseWithWorkers()
{
    const LeakCheck leak;
    EventRecorder srv;
    EventRecorder cli;
    LengthPrefixCodecFactory factory(kMaxFrame);
    srv.on_message = Echo;

    EventLoopGroup workers({2, 64});
    CHECK(workers.Start() == 0);
    EventLoopGroup clients({1, 64});
    CHECK(clients.Start() == 0);
    EventLoop base;
    CHECK(base.Init(Driven()) == 0);
    TcpServer server(base, LoopbackAnyPort(), {}, srv, factory, &workers);
    CHECK(server.Start() == 0);
    std::thread loop_thread([&] { base.Run(); });

    TcpClient client(clients.LoopAt(0), server.local_endpoint(), {}, ReconnectPolicy{}, cli, factory);
    CHECK(client.Start() == 0);
    const ConnectionHandle ch = cli.WaitConnected(0);
    CHECK(client.Send(Buf("hi")) == SendResult::Ok);
    CHECK(cli.WaitMessages(1));

    const ConnectionHandle sh = srv.WaitConnected(0);
    CHECK(sh.group() == workers.id()); // 连接在 workers 上
    CHECK(sh.group() != base.MakeHandle(0, 0).group());
    CHECK(base.table().Live() == 0);               // base 只负责 accept
    (void)ch;

    client.Stop();
    CHECK(srv.WaitClosed(0).handle == sh);
    base.Shutdown(1s);
    loop_thread.join();
    workers.Shutdown(1s);
    clients.Shutdown(1s);
}

// 到期强关：对端不读也不关（原始 socket），优雅期一到 Shutdown 就强关，Run 在有限时间内返回。
void TestShutdownForceClosesAfterGrace()
{
    const LeakCheck leak;
    EventRecorder srv;
    LengthPrefixCodecFactory factory(kMaxFrame);
    EventLoop loop;
    CHECK(loop.Init(Driven()) == 0);
    TcpServer server(loop, LoopbackAnyPort(), {}, srv, factory);
    CHECK(server.Start() == 0);

    TestClient idle(server.endpoint()); // 连上之后一声不吭，也不回应 FIN
    CHECK(Pump(loop, [&] { return srv.connected_count() == 1; }));

    const auto start = EventLoop::Clock::now();
    loop.Shutdown(100ms);
    loop.Run();
    const auto took = EventLoop::Clock::now() - start;
    CHECK(srv.closed_count() == 1);
    CHECK(took < 5s);
    srv.CheckInvariants();
}

// Start 失败的 errno 直接返回（bind 在调用线程里做完，不用等 loop）。
void TestStartErrorsComeBackSynchronously()
{
    const LeakCheck leak;
    EventRecorder rec;
    LengthPrefixCodecFactory factory(kMaxFrame);
    EventLoop loop;
    CHECK(loop.Init(Driven()) == 0);
    TcpServer first(loop, LoopbackAnyPort(), {}, rec, factory);
    CHECK(first.Start() == 0);
    TcpServer second(loop, first.local_endpoint(), {}, rec, factory);
    CHECK(second.Start() == EADDRINUSE);

    // 已经开始停机的 loop 上 Start 返回 ESHUTDOWN，不是编程错误。
    loop.Shutdown(100ms);
    loop.Run();
    TcpServer late(loop, LoopbackAnyPort(), {}, rec, factory);
    CHECK(late.Start() == ESHUTDOWN);
}

} // namespace

int main()
{
    TestSingleLoopEchoOnOneThread();
    TestSendAfterRunReturnsIsClosed();
    TestBaseWithWorkers();
    TestShutdownForceClosesAfterGrace();
    TestStartErrorsComeBackSynchronously();
    std::puts("single_loop_test: ok");
    return 0;
}
