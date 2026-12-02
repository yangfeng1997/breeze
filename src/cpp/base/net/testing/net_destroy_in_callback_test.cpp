// 在 loop 线程的回调里销毁自己所属的服务端 / 客户端（OnConnected / OnMessage / OnClosed 里 reset）。
// 销毁路径原先是同步的（CallSync 在 loop 线程上内联执行 + 等排空），回调栈随后回到已被销毁的对象里：
// KcpClient / KcpServer 在 asan 下 9 个场景里 7 个 heap-use-after-free。现在改成交给 loop 推迟销毁（同 TcpClient / TcpServer，
// 见 loop/release_when.h），这里是它的回归测试：不崩、销毁调用不阻塞（< 1 秒）、被关掉的连接都收到 OnClosed 且顺序合法。
//   ./net_destroy_in_callback_test [场景名片段]      不带参数跑全部
// 无测试框架依赖：失败即 abort；真正抓问题的是 asan。

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "base/net/kcp/kcp_client.h"
#include "base/net/kcp/kcp_server.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/testing/kcp_test_util.h"
#include "base/net/testing/net_test_util.h"

using namespace breeze;
using namespace breeze::testing;

namespace
{

// 销毁之后被关掉的连接必须都回调过 OnClosed（推迟销毁不能丢回调），且事件顺序合法。
void CheckPaired(const EventRecorder& cli, const EventRecorder& srv)
{
    CHECK(cli.connected_count() >= 1 && srv.connected_count() >= 1);
    CHECK(cli.connected_count() == cli.closed_count());
    CHECK(srv.connected_count() == srv.closed_count());
    cli.CheckInvariants();
    srv.CheckInvariants();
}

// mode：0 = OnConnected 里销毁，1 = OnMessage 里销毁，2 = OnClosed 里销毁（服务端主动关）
void KcpClientDestroyedInOwnCallback(int mode)
{
    const LeakCheck leak;
    EventRecorder srv, cli; // 声明在 group 之前：handler 活得比 loop 久
    DestroyProbe probe;
    std::unique_ptr<KcpClient> client;
    {
        StartedGroup group(EventLoopGroupOptions{2, 512});
        KcpServer server(group.LoopAt(0), KcpLoopback(), KcpServerOptions{}, srv, &group);
        CHECK(server.Start() == 0);
        auto destroy = [&] { probe.Run([&] { client.reset(); }); };
        if (mode == 0)
            cli.on_connected = [&](IConnection&) { destroy(); };
        if (mode == 1)
            cli.on_message = [&](IConnection&, std::string_view) { destroy(); };
        if (mode == 2)
        {
            cli.on_closed = [&](IConnection&, CloseReason) { destroy(); };
            srv.on_connected = [](IConnection& c) { c.handle().Close(); };
        }
        KcpClientOptions o;
        o.ticket = *server.IssueTicket(30s);
        client = std::make_unique<KcpClient>(group.LoopAt(0), *KcpEndpoint::From(server.endpoint()), std::move(o), cli);
        if (mode == 1)
            srv.on_connected = [](IConnection& c) { (void)c.Send(Buf("hello")); };
        CHECK(client->Start() == 0);
        CHECK(WaitUntil([&] { return probe.Done(); }, 30s));
        group.Shutdown(3s);
    }
    CheckPaired(cli, srv);
    probe.Verify(mode == 0 ? "kcp_client/OnConnected" : mode == 1 ? "kcp_client/OnMessage" : "kcp_client/OnClosed");
}

// mode：0 = OnConnected 里销毁服务端，1 = OnMessage 里，2 = OnClosed 里（客户端主动断开）
void KcpServerDestroyedInOwnCallback(int mode, bool with_workers)
{
    const LeakCheck leak;
    EventRecorder srv, cli;
    DestroyProbe probe;
    std::unique_ptr<KcpServer> server;
    std::unique_ptr<KcpClient> client;
    {
        StartedGroup group(EventLoopGroupOptions{2, 512});
        server = std::make_unique<KcpServer>(group.LoopAt(0), KcpLoopback(), KcpServerOptions{}, srv, with_workers ? &group : nullptr);
        CHECK(server->Start() == 0);
        auto destroy = [&] { probe.Run([&] { server.reset(); }); };
        if (mode == 0)
            srv.on_connected = [&](IConnection&) { destroy(); };
        if (mode == 1)
            srv.on_message = [&](IConnection&, std::string_view) { destroy(); };
        if (mode == 2)
            srv.on_closed = [&](IConnection&, CloseReason) { destroy(); };
        KcpClientOptions o;
        o.ticket = *server->IssueTicket(30s);
        client = std::make_unique<KcpClient>(group.LoopAt(0), *KcpEndpoint::From(server->endpoint()), std::move(o), cli);
        if (mode == 1)
            cli.on_connected = [](IConnection& c) { (void)c.Send(Buf("hello")); };
        if (mode == 2)
            cli.on_connected = [](IConnection& c) { c.handle().Close(); };
        CHECK(client->Start() == 0);
        CHECK(WaitUntil([&] { return probe.Done(); }, 30s));
        // 服务端一销毁就继续的话，客户端可能还没处理 Accept：先等它连上，下面销毁它才是"连上之后再关"。
        (void)cli.WaitConnected(0, 10s);
        client.reset();
        group.Shutdown(3s);
    }
    CheckPaired(cli, srv);
    char name[64];
    std::snprintf(name, sizeof(name), "kcp_server/%s%s", mode == 0 ? "OnConnected" : mode == 1 ? "OnMessage" : "OnClosed",
                  with_workers ? "+workers" : "");
    probe.Verify(name);
}

bool Selected(const char* filter, const char* name) { return filter == nullptr || std::strstr(name, filter) != nullptr; }

} // namespace

int main(int argc, char** argv)
{
    const char* filter = argc > 1 ? argv[1] : nullptr;
    // 每个场景开始前打一行名字：卡住 / 失败时从日志一眼看出是哪个。
    const auto run = [&](const std::string& name, auto&& fn)
    {
        if (!Selected(filter, name.c_str()))
            return;
        std::fprintf(stderr, "[ RUN ] %s\n", name.c_str());
        fn();
    };
    static constexpr const char* kModes[] = {"connected", "message", "closed"};
    for (int mode = 0; mode < 3; ++mode)
        run(std::string("kcp_client_") + kModes[mode], [&] { KcpClientDestroyedInOwnCallback(mode); });
    for (const bool w : {false, true})
        for (int mode = 0; mode < 3; ++mode)
            run(std::string("kcp_server_") + kModes[mode] + (w ? "_workers" : "_single"),
                [&] { KcpServerDestroyedInOwnCallback(mode, w); });
    std::fprintf(stderr, "done\n");
    return 0;
}
