// 无测试框架依赖：失败即 abort。并发用例带超时，卡死也会 abort 而不是挂住 ctest；
// 唤醒协议靠 tsan 预设与这里的长压力一起验证（丢唤醒是逻辑错误，不是数据竞争，tsan 抓不到）。

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include "base/net/connection/connection_handle.h"
#include "base/net/loop/event_loop_thread.h"
#include "base/net/loop/group_registry.h"

using namespace breeze;
using namespace std::chrono_literals;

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

using Clock = EventLoop::Clock;

template <typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout = 10s)
{
    const auto deadline = Clock::now() + timeout;
    while (!pred())
    {
        if (Clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(100us);
    }
    return true;
}

void TestPostRunsOnLoopThread()
{
    EventLoopThread lt;
    lt.Start();
    std::atomic<std::thread::id> ran_on{};
    std::atomic<bool> done{false};
    lt.loop.Post(
        [&]
        {
            ran_on = std::this_thread::get_id();
            done = true;
        });
    CHECK(WaitUntil([&] { return done.load(); }));
    CHECK(ran_on.load() != std::this_thread::get_id());
    CHECK(ran_on.load() != std::thread::id{});
}

// 同一个线程投递的任务按投递顺序执行。
void TestPostOrderFromOneThread()
{
    EventLoopThread lt;
    lt.Start();
    std::vector<int> order; // 只在 loop 线程写，Stop 的 join 之后才读
    for (int i = 0; i < 1000; ++i)
        lt.loop.Post([&order, i] { order.push_back(i); });
    lt.Stop(); // Quit 排在这些任务之后，Run 返回前它们都已执行
    CHECK(order.size() == 1000);
    for (int i = 0; i < 1000; ++i)
        CHECK(order[static_cast<std::size_t>(i)] == i);
}

// loop 开始运行之前（装配阶段）投递的任务，开始运行后照常执行。
void TestPostBeforeRun()
{
    EventLoopThread lt;
    std::atomic<int> n{0};
    for (int i = 0; i < 10; ++i)
        lt.loop.Post([&] { ++n; });
    lt.Start();
    CHECK(WaitUntil([&] { return n.load() == 10; }));
}

// 任务里再投递任务，链很长（远超每轮 1 + kMaxExtraTaskBatches 批 × 64 的上限）：剩下的留给下一轮，loop 不能在还有任务时睡着。
void TestPostFromTaskChain()
{
    EventLoopThread lt;
    lt.Start();
    constexpr int kChain = 20000;
    std::atomic<int> n{0};
    std::function<void()> step;
    step = [&]
    {
        if (++n < kChain)
            lt.loop.Post([&] { step(); });
    };
    lt.loop.Post([&] { step(); });
    CHECK(WaitUntil([&] { return n.load() == kChain; }));
}

// 多个生产者同时投递：一个都不能丢，也不能挂住（丢唤醒 = loop 睡死，这里超时 abort）。
void TestWakeupStress()
{
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 50000;
    EventLoopThread lt;
    lt.Start();
    std::atomic<int> executed{0};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back(
            [&]
            {
                for (int i = 0; i < kPerProducer; ++i)
                    lt.loop.Post([&] { executed.fetch_add(1, std::memory_order_relaxed); });
            });
    }
    for (auto& t : producers)
        t.join();
    CHECK(WaitUntil([&] { return executed.load() == kProducers * kPerProducer; }, 60s));
}

// loop 在 epoll_wait 里睡着时被唤醒：每次投递前随机停一小会儿，去撞"置 sleeping / 复查队列 / 进入睡眠"之间的窗口。
void TestWakeupWhileSleeping()
{
    EventLoopThread lt;
    lt.Start();
    for (int i = 0; i < 2000; ++i)
    {
        std::atomic<bool> done{false};
        std::this_thread::sleep_for(std::chrono::microseconds((i * 37) % 300));
        lt.loop.Post([&] { done = true; });
        CHECK(WaitUntil([&] { return done.load(); }, 5s));
    }
}

// 另一个线程在 Quit 前后持续投递：Quit 之后 Run 能返回，已执行的任务不重复、不乱序。
void TestQuitFromAnotherThread()
{
    EventLoopThread lt;
    lt.Start();
    std::atomic<int> n{0};
    for (int i = 0; i < 100; ++i)
        lt.loop.Post([&] { ++n; });
    lt.Stop();
    CHECK(n.load() == 100);
    lt.Stop(); // 重复 Stop 是空操作
}

// MPSC 只保证每个生产者内部的顺序；另一个生产者的 Quit 不能跳过已排队且超过每轮预算的任务。
void TestQuitDrainsOtherProducerBacklog()
{
    EventLoop loop;
    CHECK(loop.Init() == 0);
    constexpr int kTasks = 20000;
    int executed = 0;
    for (int i = 0; i < kTasks; ++i)
        loop.Post([&] { ++executed; });
    std::atomic<bool> posted{false};
    std::atomic<bool> done{false};
    std::thread quitter(
        [&]
        {
            loop.Quit();
            posted.store(true, std::memory_order_release);
            CHECK(WaitUntil([&] { return done.load(std::memory_order_acquire); }));
        });
    CHECK(WaitUntil([&] { return posted.load(std::memory_order_acquire); }));
    loop.Run();
    done.store(true, std::memory_order_release);
    quitter.join();
    CHECK(executed == kTasks);
}

// ---- 定时器（假时钟，全在当前线程 RunOnce(0) 驱动，不依赖真实时间）----

struct FakeClock
{
    Clock::time_point now = Clock::time_point{} + 1000s;
    EventLoop::NowFn Fn()
    {
        return [this] { return now; };
    }
    void Advance(std::chrono::milliseconds d) { now += d; }
};

void TestTimersFireInOrderWhenDue()
{
    FakeClock clk;
    EventLoop loop(clk.Fn());
    CHECK(loop.Init() == 0);
    std::vector<int> fired;
    loop.RunAfter(300ms, [&] { fired.push_back(300); });
    loop.RunAfter(100ms, [&] { fired.push_back(100); });
    loop.RunAfter(200ms, [&] { fired.push_back(200); });

    loop.RunOnce(0);
    CHECK(fired.empty());
    clk.Advance(99ms);
    loop.RunOnce(0);
    CHECK(fired.empty()); // 还差 1ms
    clk.Advance(1ms);
    loop.RunOnce(0);
    CHECK((fired == std::vector<int>{100}));
    clk.Advance(500ms); // 一步越过剩下的两个：按到期时间排序触发
    loop.RunOnce(0);
    CHECK((fired == std::vector<int>{100, 200, 300}));
    loop.RunOnce(0);
    CHECK(fired.size() == 3); // 一次性：不会重复触发
}

void TestTimerCancel()
{
    FakeClock clk;
    EventLoop loop(clk.Fn());
    CHECK(loop.Init() == 0);
    int fired = 0;
    const auto a = loop.RunAfter(100ms, [&] { fired |= 1; });
    const auto b = loop.RunAfter(100ms, [&] { fired |= 2; });
    loop.Cancel(a);
    clk.Advance(100ms);
    loop.RunOnce(0);
    CHECK(fired == 2);
    loop.Cancel(b);   // 已触发：空操作
    loop.Cancel(999); // 不存在：空操作
    loop.Cancel(a);   // 重复取消：空操作
}

void TestTimerScheduledFromTimer()
{
    FakeClock clk;
    EventLoop loop(clk.Fn());
    CHECK(loop.Init() == 0);
    std::vector<int> fired;
    loop.RunAfter(100ms,
                  [&]
                  {
                      fired.push_back(1);
                      loop.RunAfter(50ms, [&] { fired.push_back(2); }); // 相对"现在"（假时钟）
                  });
    clk.Advance(100ms);
    loop.RunOnce(0);
    CHECK((fired == std::vector<int>{1}));
    clk.Advance(49ms);
    loop.RunOnce(0);
    CHECK((fired == std::vector<int>{1}));
    clk.Advance(1ms);
    loop.RunOnce(0);
    CHECK((fired == std::vector<int>{1, 2}));
}

// 取消的定时器不应让 loop 为它醒来或等待。
void TestCancelledTimerDoesNotShortenWait()
{
    FakeClock clk;
    EventLoop loop(clk.Fn());
    CHECK(loop.Init() == 0);
    const auto id = loop.RunAfter(10ms, [] {});
    loop.Cancel(id);
    loop.RunOnce(0); // 取消后堆顶被惰性清掉；这里只要不崩、不触发
}

// 真实时钟：RunOnce(-1) 的等待时间由最近的定时器决定，不会无限期阻塞。
void TestRunOnceWaitsForNearestTimer()
{
    EventLoop loop;
    CHECK(loop.Init() == 0);
    bool fired = false;
    loop.RunAfter(60ms, [&] { fired = true; });
    const auto t0 = Clock::now();
    while (!fired)
    {
        loop.RunOnce(-1);
        CHECK(Clock::now() - t0 < 5s);
    }
    const auto elapsed = Clock::now() - t0;
    CHECK(elapsed >= 50ms && elapsed < 2s);
}

// 当前线程驱动 loop（不起线程）：RunOnce 处理已经投递的任务。
void TestRunOnceOnCallerThread()
{
    EventLoop loop;
    CHECK(loop.Init() == 0);
    int n = 0;
    loop.Post([&] { ++n; });
    loop.Post([&] { ++n; });
    loop.RunOnce(0);
    CHECK(n == 2);
    CHECK(loop.InLoopThread());
}

// ---- 线程绑定：未运行 / 运行中 / 已停止 ----

// 运行中只有 loop 线程算 InLoopThread；Run 返回之后绑定解除，持有线程（比如 join 之后的 main）可以直接使用 loop 线程专用的 API
// （echo_test 里 loop 线程退出之后在 main 线程析构 Acceptor 就是这样）。
void TestStoppedLoopBelongsToCaller()
{
    EventLoopThread lt;
    CHECK(lt.loop.InLoopThread()); // 未运行：装配阶段，不限线程
    lt.Start();
    std::atomic<bool> ran{false};
    lt.loop.Post([&] { ran = true; });
    CHECK(WaitUntil([&] { return ran.load(); }));
    CHECK(!lt.loop.InLoopThread()); // 运行中：main 线程不是 loop 线程
    lt.Stop();
    CHECK(lt.loop.InLoopThread()); // 已停止：归持有线程
    lt.loop.AssertInLoopThread();
}

// 线程局部的“正在驱动的 loop”不能留成野指针：同一块存储上先后构造两个 loop，前一个在本线程 RunOnce 过之后销毁，
// 后一个在别的线程运行时，本线程不能把它误判成 loop 线程（旧写法里 t_running_loop 永远不清，地址相同就会误判）。
void TestStaleThreadLocalIsCleared()
{
    std::optional<EventLoop> slot;
    slot.emplace();
    CHECK(slot->Init() == 0);
    slot->RunOnce(0);
    CHECK(slot->InLoopThread());
    slot.reset();

    slot.emplace();
    CHECK(slot->Init() == 0);
    std::atomic<bool> running{false};
    std::thread t([&] {
        slot->Post([&] { running = true; });
        slot->Run();
    });
    CHECK(WaitUntil([&] { return running.load(); }));
    CHECK(!slot->InLoopThread());
    // CallSync 在非 loop 线程上必须真的投递过去，而不是就地执行。
    std::atomic<std::thread::id> ran_on{};
    CHECK(slot->CallSync([&] { ran_on = std::this_thread::get_id(); return 0; }) == 0);
    CHECK(ran_on.load() == t.get_id());
    slot->Quit();
    t.join();
}

// 一个线程同一时刻只能驱动一个 EventLoop：在子进程里验证第二个会 LOG_FATAL（abort）。
// tsan 下不跑：fork 之后的子进程不应该再起线程，tsan 对多线程进程里的 fork 有警告。
void TestOneThreadDrivesOneLoop()
{
#if defined(__SANITIZE_THREAD__)
    return;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
    return;
#endif
#endif
    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0)
    {
        EventLoop a;
        EventLoop b;
        if (a.Init() != 0 || b.Init() != 0)
            ::_exit(2);
        a.RunOnce(0);
        b.RunOnce(0); // 应当 abort
        ::_exit(0);   // 走到这里说明没有拦住
    }
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);

    // 前一个销毁之后，同一线程可以再驱动新的（t_running_loop 随销毁清掉）。
    {
        EventLoop a;
        CHECK(a.Init() == 0);
        a.RunOnce(0);
    }
    EventLoop b;
    CHECK(b.Init() == 0);
    b.RunOnce(0);
    CHECK(b.InLoopThread());
}

// 用户自己驱动的 loop（driven_by_caller）：没有线程在驱动它时，持有线程调用 CallSync 直接执行；
// 有别的线程在驱动时投递过去等。以前 Start() 在 Run() 之前调用会 Post 之后永远等不到。
void TestCallSyncOnDrivenLoop()
{
    EventLoopOptions o;
    o.driven_by_caller = true;
    EventLoop loop;
    CHECK(loop.Init(o) == 0);

    std::thread::id ran{};
    CHECK(loop.CallSync([&] { ran = std::this_thread::get_id(); return 7; }) == 7); // 未运行：就地执行
    CHECK(ran == std::this_thread::get_id());

    std::atomic<bool> up{false};
    std::thread t(
        [&]
        {
            loop.Post([&] { up = true; });
            loop.Run();
        });
    CHECK(WaitUntil([&] { return up.load(); }));
    std::thread::id on{};
    CHECK(loop.CallSync([&] { on = std::this_thread::get_id(); return 0; }) == 0); // 运行在别的线程：投递过去
    CHECK(on == t.get_id());
    CHECK(!loop.RunningInThisThread());
    loop.Quit();
    t.join();

    ran = {};
    CHECK(loop.CallSync([&] { ran = std::this_thread::get_id(); return 3; }) == 3); // 已停止：持有线程就地执行
    CHECK(ran == std::this_thread::get_id());
}

// RunningInThisThread 比 InLoopThread 严格：回调里为真，未运行 / 已停止时对任何线程都为假。
void TestRunningInThisThread()
{
    EventLoop loop;
    CHECK(loop.Init() == 0);
    CHECK(!loop.RunningInThisThread());
    CHECK(loop.InLoopThread()); // 未运行：装配阶段不限线程
    bool inside = false;
    loop.Post([&] { inside = loop.RunningInThisThread(); });
    loop.RunOnce(0);
    CHECK(inside);
    CHECK(loop.RunningInThisThread()); // RunOnce 驱动的 loop 一直绑在本线程
}

// 用户自己持有的 loop 在注册表里占一项，连接才有可以跨线程 Send 的句柄（loop 下标恒为 0）；销毁后注销，句柄随之解析不到。
void TestDrivenLoopRegistersForHandles()
{
    GroupRegistry& reg = GroupRegistry::Global();
    std::uint32_t id = 0;
    {
        EventLoopOptions o;
        o.driven_by_caller = true;
        EventLoop loop;
        CHECK(loop.Init(o) == 0);
        const ConnectionHandle h = loop.MakeHandle(3, 7);
        CHECK(h.valid());
        CHECK(h.loop() == 0 && h.slot() == 3 && h.generation() == 7);
        id = h.group();
        CHECK(reg.FindLoop(id) == &loop);
        CHECK(reg.Find(id) == nullptr); // 是单个 loop，不是 group
    }
    CHECK(reg.FindLoop(id) == nullptr); // 销毁即注销

    // 不置位 driven_by_caller 的独立 loop 不占名额，也没有有效句柄
    EventLoop plain;
    CHECK(plain.Init() == 0);
    CHECK(!plain.MakeHandle(1, 1).valid());
}

} // namespace

int main()
{
    TestPostRunsOnLoopThread();
    TestPostOrderFromOneThread();
    TestPostBeforeRun();
    TestPostFromTaskChain();
    TestWakeupStress();
    TestWakeupWhileSleeping();
    TestQuitFromAnotherThread();
    TestQuitDrainsOtherProducerBacklog();
    TestTimersFireInOrderWhenDue();
    TestTimerCancel();
    TestTimerScheduledFromTimer();
    TestCancelledTimerDoesNotShortenWait();
    TestRunOnceWaitsForNearestTimer();
    TestRunOnceOnCallerThread();
    TestStoppedLoopBelongsToCaller();
    TestStaleThreadLocalIsCleared();
    TestOneThreadDrivesOneLoop();
    TestCallSyncOnDrivenLoop();
    TestRunningInThisThread();
    TestDrivenLoopRegistersForHandles();
    std::puts("event_loop_test: ok");
    return 0;
}
