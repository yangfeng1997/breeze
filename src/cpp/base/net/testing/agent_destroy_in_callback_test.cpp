// 在 loop 线程的回调里销毁自己所属的 AgentClient / ShmChannelServer（同 net_destroy_in_callback_test 的 KCP 部分）。
//   ./agent_destroy_in_callback_test [场景名片段]      不带参数跑全部
// 两条传输各跑一遍：共享内存（回调在读环的事件里）与仅 UDS（回调是普通的连接回调）。
// 无测试框架依赖：失败即 abort；真正抓问题的是 asan。

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "base/net/agent/agent_client.h"
#include "base/net/agent/agent_server.h"
#include "base/net/agent/route_table.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/testing/shm_channel_test_util.h"

using namespace shmtest;
using namespace breeze::agent;

namespace
{

AgentClientOptions Opts(Transport tr)
{
    AgentClientOptions o;
    o.busid = "c1";
    o.transport = tr;
    o.tx_capacity = shm::kMinRingCapacity;
    o.rx_capacity = shm::kMinRingCapacity;
    o.reconnect = ReconnectPolicy{20ms, 200ms, 2.0, 0.0};
    o.handshake_timeout = 3s;
    return o;
}

const char* Name(Transport tr) { return tr == Transport::kUdsOnly ? "uds" : "shm"; }

// ---- AgentClient 在自己的回调里销毁 ----
// mode：0 = OnConnected，1 = OnMessage，2 = OnClosed（客户端自己 Stop，在 loop 线程上发起，避免和主线程赛跑）
void AgentClientDestroyedInOwnCallback(int mode, Transport tr)
{
    const LeakCheck leak;
    DestroyProbe probe;
    {
        Env env(NoRetention(), true);
        EchoOnUds(env);
        EventRecorder rec; // 声明在 group 之前：handler 活得比 loop 久
        std::unique_ptr<AgentClient> client;
        EventLoopGroup group(EventLoopGroupOptions{1, 256});
        CHECK(group.Start() == 0);
        auto destroy = [&] { probe.Run([&] { client.reset(); }); };
        if (mode == 0)
            rec.on_connected = [&](IConnection&) { destroy(); };
        if (mode == 1)
            rec.on_message = [&](IConnection&, std::string_view) { destroy(); };
        if (mode == 2)
            rec.on_closed = [&](IConnection&, CloseReason) { destroy(); };
        client = std::make_unique<AgentClient>(group.LoopAt(0), env.ep, Opts(tr), rec);
        CHECK(client->Start() == 0);
        if (mode == 1)
        {
            CHECK(WaitUntil([&] { return client->handle().valid(); }, 10s)); // 句柄在 destroy 之前只由 loop 线程之外读一次
            (void)client->Send(Buf("hello"));
        }
        if (mode == 2)
        {
            (void)rec.WaitConnected(0, 10s); // 超时会 abort
            AgentClient* raw = client.get();
            group.LoopAt(0).Post([raw] { raw->Stop(); });
        }
        CHECK(WaitUntil([&] { return probe.Done(); }, 30s));
        group.Shutdown(3s);
        CHECK(rec.connected_count() == rec.closed_count());
        rec.CheckInvariants();
    }
    char name[64];
    std::snprintf(name, sizeof(name), "agent_client/%s/%s", mode == 0 ? "OnConnected" : mode == 1 ? "OnMessage" : "OnClosed", Name(tr));
    probe.Verify(name);
}

// ---- ShmChannelServer 在自己的回调里销毁 ----
// shm：读环事件（OnReadable）里销毁；uds：仅 UDS 连接的 OnMessage 里销毁。
void ShmChannelServerDestroyedInOwnCallback(Transport tr)
{
    const LeakCheck leak;
    DestroyProbe probe;
    {
        Env env(NoRetention(), true);
        EchoOnUds(env);
        auto destroy = [&] { probe.Run([&] { env.server.reset(); }); };
        if (tr == Transport::kUdsOnly)
        {
            auto echo = env.uds_events.on_message;
            env.uds_events.on_message = [echo, destroy](IConnection& c, std::string_view p)
            {
                echo(c, p);
                destroy();
            };
        }
        else
            env.handler.SetReadableHook([destroy] { destroy(); });
        EventRecorder rec;
        EventLoopGroup group(EventLoopGroupOptions{1, 256});
        CHECK(group.Start() == 0);
        AgentClient client(group.LoopAt(0), env.ep, Opts(tr), rec);
        CHECK(client.Start() == 0);
        CHECK(WaitUntil([&] { return client.handle().valid(); }, 10s));
        (void)client.Send(Buf("hello"));
        CHECK(WaitUntil([&] { return probe.Done(); }, 30s));
    }
    probe.Verify(tr == Transport::kUdsOnly ? "shm_channel_server/uds" : "shm_channel_server/shm");
}

// ---- AgentServer：不支持，必须当场 LOG_FATAL ----
// AgentServer 自带路由器当处理器，推迟销毁会回调到已销毁的路由器，所以在自己 loop 的线程里销毁要直接中止，
// 不是静默地留一个悬空的处理器（见 agent_server.h）。会 abort，所以放在子进程里跑：父进程核对"被 SIGABRT 杀死、输出里有那句诊断"。
// ctest 的 PASS_REGULAR_EXPRESSION 不行：被信号杀死的进程一律算失败，不看输出。
void AgentServerDestroyedOnItsLoopAborts()
{
    TempDir dir;
    EventLoopGroup group(EventLoopGroupOptions{1, 256});
    CHECK(group.Start() == 0);
    StaticRouteTable table;
    auto server = std::make_unique<AgentServer>(group.LoopAt(0), dir.Unix("agent.sock"), table);
    CHECK(server->Start() == 0);
    group.LoopAt(0).Post([&] { server.reset(); });
    std::this_thread::sleep_for(10s);
    std::fprintf(stderr, "AgentServer 在自己的 loop 线程里被销毁，却没有中止\n");
}

// 必须在创建任何线程之前调用（fork 之后子进程里只有调用线程）。
void CheckAgentServerDestroyedOnItsLoopAborts()
{
    int fds[2];
    CHECK(::pipe(fds) == 0);
    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0)
    {
        ::dup2(fds[1], 1); // 日志写在哪个流上都收得到
        ::dup2(fds[1], 2);
        ::close(fds[0]);
        ::close(fds[1]);
        AgentServerDestroyedOnItsLoopAborts();
        ::_exit(0); // 走到这里就是没有中止
    }
    ::close(fds[1]);
    std::string out;
    char buf[4096];
    for (ssize_t n; (n = ::read(fds[0], buf, sizeof(buf))) > 0;)
        out.append(buf, static_cast<std::size_t>(n));
    ::close(fds[0]);
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    CHECK(out.find("AgentServer 不能在自己 loop 的线程里销毁") != std::string::npos);
}

bool Selected(const char* filter, const char* name) { return filter == nullptr || std::strstr(name, filter) != nullptr; }

} // namespace

int main(int argc, char** argv)
{
    const char* filter = argc > 1 ? argv[1] : nullptr;
    if (Selected(filter, "agent_server_destroyed_on_its_loop_aborts")) // 要 fork：放在最前面，此时还没有线程
    {
        std::fprintf(stderr, "[ RUN ] agent_server_destroyed_on_its_loop_aborts\n");
        CheckAgentServerDestroyedOnItsLoopAborts();
    }
    // 每个场景开始前打一行名字：卡住 / 失败时从日志一眼看出是哪个。
    const auto run = [&](const std::string& name, auto&& fn)
    {
        if (!Selected(filter, name.c_str()))
            return;
        std::fprintf(stderr, "[ RUN ] %s\n", name.c_str());
        fn();
    };
    static constexpr const char* kModes[] = {"connected", "message", "closed"};
    for (const Transport tr : {Transport::kShmRequired, Transport::kUdsOnly})
    {
        const std::string t = Name(tr);
        for (int mode = 0; mode < 3; ++mode)
            run(std::string("agent_client_") + kModes[mode] + "_" + t, [&] { AgentClientDestroyedInOwnCallback(mode, tr); });
        run("shm_server_" + t, [&] { ShmChannelServerDestroyedInOwnCallback(tr); });
    }
    std::fprintf(stderr, "done\n");
    return 0;
}
