// 后端契约：IFdWatcher / IEventBackend 的行为，在 EpollBackend 与 PollBackend 上各跑一遍（同一组用例，模板参数是后端类型）；
// 外加 EventLoop 不依赖 fd 的证明（FakeBackend：没有 fd、没有 IFdWatcher）。
// 无测试框架依赖：失败即 abort。并发用例带超时，卡死也会 abort 而不是挂住 ctest。
//
// 用 InjectBatchForTest 手工固定“同一批事件”的顺序，不依赖内核返回顺序：
// 这是“同一批里先到的回调注销了后到的源”这类场景唯一能确定性复现的办法。

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "base/net/io/epoll/epoll_backend.h"
#include "base/net/io/event_backend_interface.h"
#include "base/net/io/fd_watcher_interface.h"
#include "base/net/io/poll/poll_backend.h"
#include "base/net/io/ready_event.h"
#include "base/net/loop/event_loop.h"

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

using Clock = std::chrono::steady_clock;

template <typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout = 20s)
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

struct Pipe
{
    int r = -1;
    int w = -1;
    Pipe()
    {
        int fds[2];
        CHECK(::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0);
        r = fds[0];
        w = fds[1];
    }
    ~Pipe()
    {
        if (r >= 0)
            ::close(r);
        if (w >= 0)
            ::close(w);
    }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    void Poke() const
    {
        const char c = 1;
        CHECK(::write(w, &c, 1) == 1);
    }
    void Drain() const
    {
        char buf[16];
        while (::read(r, buf, sizeof(buf)) > 0)
        {
        }
    }
};

// 事件源的拥有者：记下被回调的次数与最后的事件位，可选地在回调里做点什么。
struct Probe
{
    Probe() = default;
    Probe(const Probe&) = delete;
    Probe& operator=(const Probe&) = delete;

    EventSource source = EventSource::Of<Probe, &Probe::OnEvents>(this);
    int calls = 0;
    std::uint32_t last = 0;
    std::function<void()> hook;

    void OnEvents(std::uint32_t events)
    {
        ++calls;
        last = events;
        if (hook)
            hook();
    }
};

template <class B>
std::unique_ptr<B> MakeBackend()
{
    auto b = std::make_unique<B>();
    CHECK(b->Init() == 0);
    return b;
}

// ---- IFdWatcher ----

// 同一批里先到的回调注销了后到的源：旧事件被丢弃；同一个源重新 Watch 之后恢复分发。
template <class B>
void TestUnwatchDropsPendingEventInSameBatch()
{
    auto b = MakeBackend<B>();
    Pipe pa;
    Pipe pb;
    Probe a;
    Probe victim;
    CHECK(b->Watch(pa.r, POLLIN, a.source) == 0);
    CHECK(b->Watch(pb.r, POLLIN, victim.source) == 0);
    a.hook = [&] { b->Unwatch(pb.r, victim.source); };

    const ReadyEvent batch[] = {{&a.source, POLLIN}, {&victim.source, POLLIN}};
    b->InjectBatchForTest(batch, 2);
    b->Dispatch();
    CHECK(a.calls == 1);
    CHECK(victim.calls == 0);
    CHECK(!victim.source.armed());

    CHECK(b->Watch(pb.r, POLLIN, victim.source) == 0); // 同一个源重新 Watch：回调常驻，恢复分发
    const ReadyEvent again[] = {{&victim.source, POLLIN}};
    b->InjectBatchForTest(again, 1);
    b->Dispatch();
    CHECK(victim.calls == 1);
}

// 同一个 fd 换了拥有者：旧源的残留事件不进新拥有者（握手→数据连接移交同一个 fd 就是这种用法）。
template <class B>
void TestSameFdNewOwnerGetsOnlyItsOwnEvents()
{
    auto b = MakeBackend<B>();
    Pipe p;
    Probe old_owner;
    Probe new_owner;
    CHECK(b->Watch(p.r, POLLIN, old_owner.source) == 0);
    b->Unwatch(p.r, old_owner.source);
    CHECK(b->Watch(p.r, POLLIN, new_owner.source) == 0);

    const ReadyEvent batch[] = {{&old_owner.source, POLLIN}, {&new_owner.source, POLLIN}};
    b->InjectBatchForTest(batch, 2);
    b->Dispatch();
    CHECK(old_owner.calls == 0);
    CHECK(new_owner.calls == 1);
}

// 登记失败：返回 errno，源保持未生效；已经登记的源不受影响。
template <class B>
void TestWatchFailureLeavesSourceDisarmed()
{
    auto b = MakeBackend<B>();
    Probe bad;
    CHECK(b->Watch(-1, POLLIN, bad.source) != 0);
    CHECK(!bad.source.armed());

    Pipe p;
    Probe first;
    Probe second;
    CHECK(b->Watch(p.r, POLLIN, first.source) == 0);
    CHECK(b->Watch(p.r, POLLIN, second.source) == EEXIST); // 同一个 fd 不能重复登记
    CHECK(!second.source.armed());
    CHECK(first.source.armed());

    const ReadyEvent batch[] = {{&bad.source, POLLIN}, {&second.source, POLLIN}, {&first.source, POLLIN}};
    b->InjectBatchForTest(batch, 3);
    b->Dispatch();
    CHECK(bad.calls == 0 && second.calls == 0 && first.calls == 1);
}

// 回调里可以销毁自己：Dispatch 在回调返回后不再访问它（asan / tsan 下会抓到违反）。
struct SelfDestroy
{
    EventSource source = EventSource::Of<SelfDestroy, &SelfDestroy::OnEvents>(this);
    IFdWatcher* watcher = nullptr;
    int fd = -1;
    void OnEvents(std::uint32_t)
    {
        watcher->Unwatch(fd, source);
        delete this;
    }
};

template <class B>
void TestCallbackMayDestroyItsOwnSource()
{
    auto b = MakeBackend<B>();
    Pipe p;
    Pipe q;
    auto* victim = new SelfDestroy;
    victim->watcher = b.get();
    victim->fd = p.r;
    CHECK(b->Watch(p.r, POLLIN, victim->source) == 0);
    Probe after;
    CHECK(b->Watch(q.r, POLLIN, after.source) == 0);

    const ReadyEvent batch[] = {{&victim->source, POLLIN}, {&after.source, POLLIN}};
    b->InjectBatchForTest(batch, 2);
    b->Dispatch();
    CHECK(after.calls == 1); // 自毁之后，同一批里后面的源照常分发
}

// 回调里登记新的 fd：下一次 Wait 能收到它的事件。
template <class B>
void TestWatchFromInsideCallback()
{
    auto b = MakeBackend<B>();
    Pipe pa;
    Pipe pl;
    Probe a;
    Probe late;
    CHECK(b->Watch(pa.r, POLLIN, a.source) == 0);
    a.hook = [&] { CHECK(b->Watch(pl.r, POLLIN, late.source) == 0); };

    const ReadyEvent batch[] = {{&a.source, POLLIN}};
    b->InjectBatchForTest(batch, 1);
    b->Dispatch();
    CHECK(late.source.armed());
    pl.Poke();
    CHECK(b->Wait(1000) == 1);
    b->Dispatch();
    CHECK(late.calls == 1);
}

// Modify 只改关注的事件，源不变；关注集为空时（PauseRead）仍然收得到 ERR / HUP。
template <class B>
void TestModifyChangesInterestKeepsSource()
{
    auto b = MakeBackend<B>();
    int sv[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
    Probe s;
    CHECK(b->Watch(sv[0], POLLIN, s.source) == 0);
    CHECK(b->Wait(0) == 0); // 只关心可读、此刻没有数据
    b->Modify(sv[0], POLLOUT, s.source);
    CHECK(b->Wait(1000) == 1); // 空的 socket 总是可写
    b->Dispatch();
    CHECK(s.calls == 1);
    CHECK((s.last & POLLOUT) != 0);

    b->Modify(sv[0], 0, s.source); // 什么都不关心
    CHECK(b->Wait(0) == 0);
    ::close(sv[1]); // 对端关闭：内核总会报 HUP，不需要订阅
    CHECK(b->Wait(1000) == 1);
    b->Dispatch();
    CHECK(s.calls == 2);
    CHECK((s.last & (POLLHUP | POLLRDHUP | POLLIN)) != 0);
    b->Unwatch(sv[0], s.source);
    ::close(sv[0]);
}

// ---- IEventBackend ----

// Wait 只收集、不回调；Dispatch 才分发。
template <class B>
void TestWaitCollectsDispatchCallsBack()
{
    auto b = MakeBackend<B>();
    Pipe p;
    Probe s;
    CHECK(b->Watch(p.r, POLLIN, s.source) == 0);
    p.Poke();
    CHECK(b->Wait(1000) == 1);
    CHECK(s.calls == 0); // Wait 不回调使用方
    b->Dispatch();
    CHECK(s.calls == 1);
    CHECK((s.last & POLLIN) != 0);
    p.Drain();
    CHECK(b->Wait(0) == 0);
}

template <class B>
void TestWaitTimesOut()
{
    auto b = MakeBackend<B>();
    const auto t0 = Clock::now();
    CHECK(b->Wait(30) == 0);
    CHECK(Clock::now() - t0 >= 25ms);
}

// 另一个线程 Wake：阻塞中的 Wait 返回；Dispatch 读空唤醒计数，下一次 Wait 不会空转。
template <class B>
void TestWakeFromOtherThread()
{
    auto b = MakeBackend<B>();
    std::atomic<bool> returned{false};
    std::thread t(
        [&]
        {
            (void)b->Wait(-1);
            returned = true;
        });
    std::this_thread::sleep_for(50ms);
    CHECK(!returned.load());
    b->Wake();
    CHECK(WaitUntil([&] { return returned.load(); }));
    t.join();
    b->Dispatch();
    CHECK(b->Wait(0) == 0);
}

// 唤醒先于 Wait：计数持久，Wait 立即返回（和 eventfd 的语义一致，EventLoop 的“睡前复查”握手依赖它）。
template <class B>
void TestWakeBeforeWaitIsNotLost()
{
    auto b = MakeBackend<B>();
    b->Wake();
    const auto t0 = Clock::now();
    CHECK(b->Wait(5000) == 1);
    CHECK(Clock::now() - t0 < 2s);
    b->Dispatch();
}

template <class B>
void RunBackendContract()
{
    TestUnwatchDropsPendingEventInSameBatch<B>();
    TestSameFdNewOwnerGetsOnlyItsOwnEvents<B>();
    TestWatchFailureLeavesSourceDisarmed<B>();
    TestCallbackMayDestroyItsOwnSource<B>();
    TestWatchFromInsideCallback<B>();
    TestModifyChangesInterestKeepsSource<B>();
    TestWaitCollectsDispatchCallsBack<B>();
    TestWaitTimesOut<B>();
    TestWakeFromOtherThread<B>();
    TestWakeBeforeWaitIsNotLost<B>();
}

// ---- PollBackend 特有：已登记的 fd 在 Unwatch 之前被关闭 ----
// epoll 靠内核自动摘除，这种违规“碰巧没事”；poll 会报 POLLNVAL，后端摘掉这条登记且不碰（可能已销毁的）拥有者。
void TestPollDropsClosedFdWithoutUnwatch()
{
    auto b = MakeBackend<PollBackend>();
    Probe s;
    {
        Pipe p;
        CHECK(b->Watch(p.r, POLLIN, s.source) == 0);
        ::close(p.r); // 违规：没有先 Unwatch
        p.r = -1;
        CHECK(b->Wait(0) == 0); // 被摘掉，没有事件，也没有回调
        CHECK(s.calls == 0);
    }
    // 摘掉之后同一个 fd 号（很可能被新管道复用）可以重新登记
    Pipe q;
    Probe s2;
    CHECK(b->Watch(q.r, POLLIN, s2.source) == 0);
    b->Unwatch(q.r, s2.source);
}

// ---- FakeBackend：没有 fd、没有 IFdWatcher 的后端，用来证明 EventLoop 本身不依赖 epoll ----

class FakeBackend final : public IEventBackend
{
public:
    [[nodiscard]] int Init() override { return 0; }

    int Wait(int timeout_ms) override
    {
        waits.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock lk(mu_);
        if (!woken_ && timeout_ms != 0)
        {
            if (timeout_ms < 0)
                cv_.wait(lk, [&] { return woken_; });
            else
                cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return woken_; });
        }
        const bool was = woken_;
        woken_ = false;
        return was ? 1 : 0;
    }

    void Dispatch() override { dispatches.fetch_add(1, std::memory_order_relaxed); }

    void Wake() noexcept override
    {
        {
            const std::lock_guard lk(mu_);
            woken_ = true;
        }
        cv_.notify_one();
    }

    // watcher() 用默认实现：返回空。

    std::atomic<int> waits{0};
    std::atomic<int> dispatches{0};

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool woken_ = false; // 与 eventfd 一样持久：Wake 先于 Wait 也不会丢
};

struct FakeLoop
{
    FakeLoop()
    {
        auto fake = std::make_unique<FakeBackend>();
        backend = fake.get();
        CHECK(loop.InitWithBackendForTest({}, std::move(fake)) == 0);
        thread = std::thread([this] { loop.Run(); });
    }
    ~FakeLoop() { Stop(); }
    void Stop()
    {
        if (!thread.joinable())
            return;
        loop.Quit();
        thread.join();
    }
    EventLoop loop;
    FakeBackend* backend = nullptr;
    std::thread thread;
};

void TestLoopRunsWithoutFdsOrWatcher()
{
    FakeLoop f;
    CHECK(f.loop.watcher() == nullptr);
    std::atomic<std::thread::id> ran_on{};
    std::atomic<bool> done{false};
    f.loop.Post(
        [&]
        {
            ran_on = std::this_thread::get_id();
            done = true;
        });
    CHECK(WaitUntil([&] { return done.load(); }));
    CHECK(ran_on.load() != std::this_thread::get_id());
}

// 多生产者并发 Post：没有丢唤醒（丢了就会超时 abort）。
void TestNoLostWakeupWithFakeBackend()
{
    FakeLoop f;
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 20000;
    std::atomic<int> executed{0};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back(
            [&]
            {
                for (int i = 0; i < kPerProducer; ++i)
                    f.loop.Post([&] { executed.fetch_add(1, std::memory_order_relaxed); });
            });
    }
    for (auto& t : producers)
        t.join();
    CHECK(WaitUntil([&] { return executed.load() == kProducers * kPerProducer; }, 60s));
}

// 定时器经 Wait 的超时到期：loop 算出的等待时长被后端遵守。
void TestTimerFiresWithFakeBackend()
{
    FakeLoop f;
    std::atomic<bool> fired{false};
    const auto t0 = Clock::now();
    f.loop.Post([&] { f.loop.RunAfter(40ms, [&] { fired = true; }); });
    CHECK(WaitUntil([&] { return fired.load(); }));
    CHECK(Clock::now() - t0 >= 35ms);
}

// Quit 之前投递的任务在 Run 返回前都执行完。
void TestQuitDrainsPostedTasks()
{
    FakeLoop f;
    constexpr int kTasks = 5000;
    std::atomic<int> executed{0};
    for (int i = 0; i < kTasks; ++i)
        f.loop.Post([&] { executed.fetch_add(1, std::memory_order_relaxed); });
    f.Stop(); // Quit + join
    CHECK(executed.load() == kTasks);
}

// 每一轮 Wait 之后都有一次 Dispatch（EventLoop 不会跳过分发，也不会在 Wait 里回调）。
void TestEveryWaitIsFollowedByDispatch()
{
    FakeLoop f;
    for (int i = 0; i < 50; ++i)
    {
        std::atomic<bool> done{false};
        f.loop.Post([&] { done = true; });
        CHECK(WaitUntil([&] { return done.load(); }));
    }
    f.Stop();
    const int waits = f.backend->waits.load();
    const int dispatches = f.backend->dispatches.load();
    CHECK(waits > 0);
    CHECK(dispatches == waits); // Run 返回时每一轮 RunOnce 都已完成：Wait 与 Dispatch 成对
}

} // namespace

int main()
{
    RunBackendContract<EpollBackend>();
    RunBackendContract<PollBackend>();
    TestPollDropsClosedFdWithoutUnwatch();

    TestLoopRunsWithoutFdsOrWatcher();
    TestNoLostWakeupWithFakeBackend();
    TestTimerFiresWithFakeBackend();
    TestQuitDrainsPostedTasks();
    TestEveryWaitIsFollowedByDispatch();
    std::puts("event_backend_test: ok");
    return 0;
}
