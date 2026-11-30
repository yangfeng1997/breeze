// 后端选择：默认后端与环境变量 BREEZE_NET_TEST_BACKEND 一致，且 EventLoop / EventLoopGroup 真的用了它。
//
// 这个测试带 *_poll 变体：它保证“全部网络测试在 poll 下复跑”不是空话——环境变量没生效、悄悄跑成 epoll，
// 变体照样全绿，那种“通过”什么也证明不了。判据是 /proc/self/fd 里有没有 epoll 的匿名 inode：
// epoll 后端会有一个，poll 后端没有。
// 无测试框架依赖：失败即 abort。

#include <dirent.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "base/net/io/event_backend_factory.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"

using namespace breeze;

#define CHECK(cond)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                              \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

namespace
{

// 本进程是否有 epoll 实例（anon_inode:[eventpoll]）。
bool HasEpollInstance()
{
    DIR* d = ::opendir("/proc/self/fd");
    CHECK(d != nullptr);
    bool found = false;
    while (const dirent* e = ::readdir(d))
    {
        if (e->d_name[0] == '.')
            continue;
        char target[128];
        const std::string path = std::string("/proc/self/fd/") + e->d_name;
        const ssize_t n = ::readlink(path.c_str(), target, sizeof(target) - 1);
        if (n <= 0)
            continue;
        target[n] = '\0';
        if (std::strstr(target, "[eventpoll]") != nullptr)
            found = true;
    }
    ::closedir(d);
    return found;
}

bool WantPoll()
{
    const char* v = std::getenv("BREEZE_NET_TEST_BACKEND");
    return v != nullptr && std::strcmp(v, "poll") == 0;
}

void TestDefaultKindFollowsEnvironment()
{
    CHECK(DefaultBackendKind() == (WantPoll() ? BackendKind::Poll : BackendKind::Epoll));
    CHECK(ResolveBackendKind(BackendKind::Default) == DefaultBackendKind());
    CHECK(ResolveBackendKind(BackendKind::Poll) == BackendKind::Poll);
    CHECK(ResolveBackendKind(BackendKind::Epoll) == BackendKind::Epoll);
}

void TestLoopUsesTheDefaultBackend()
{
    CHECK(!HasEpollInstance()); // 起点：本进程还没有任何 loop
    {
        EventLoop loop;
        CHECK(loop.Init() == 0);
        CHECK(loop.watcher() != nullptr);
        CHECK(HasEpollInstance() == !WantPoll());
    }
    CHECK(!HasEpollInstance());
}

void TestExplicitKindOverridesDefault()
{
    {
        EventLoop loop;
        EventLoopOptions o;
        o.backend = BackendKind::Poll;
        CHECK(loop.Init(o) == 0);
        CHECK(!HasEpollInstance());
    }
    {
        EventLoop loop;
        EventLoopOptions o;
        o.backend = BackendKind::Epoll;
        CHECK(loop.Init(o) == 0);
        CHECK(HasEpollInstance());
    }
}

// EventLoopGroup 里的各个 loop 走同一条默认路径（net_test_util 里绝大多数用例经它起 loop）。
void TestGroupLoopsUseTheDefaultBackend()
{
    {
        EventLoopGroup group({.io_threads = 2, .max_connections_per_loop = 16});
        CHECK(group.Start() == 0);
        CHECK(HasEpollInstance() == !WantPoll());
        group.Shutdown(std::chrono::milliseconds(0));
    } // loop 随 group 析构才销毁（Shutdown 只停线程）
    CHECK(!HasEpollInstance());
}

} // namespace

int main()
{
    TestDefaultKindFollowsEnvironment();
    TestLoopUsesTheDefaultBackend();
    TestExplicitKindOverridesDefault();
    TestGroupLoopsUseTheDefaultBackend();
    std::puts("backend_selection_test: ok");
    return 0;
}
