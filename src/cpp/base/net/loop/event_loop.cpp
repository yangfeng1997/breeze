#include "base/net/loop/event_loop.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <iterator>
#include <mutex>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/connection/connection_interface.h"
#include "base/net/loop/group_registry.h"

namespace breeze
{

EventLoop::EventLoop(NowFn now)
    : now_(std::move(now))
{
}

// 在这里定义（而不是头文件里默认）：销毁连接表需要 IConnection 是完整类型。
// 没有走正常关闭流程就析构时，剩下的连接直接销毁（fd 随之关闭），不再回调 OnClosed。
void EventLoop::Shutdown(std::chrono::milliseconds grace)
{
    Post(
        [this, grace]
        {
            if (draining_)
                return;
            draining_ = true;
            BeginShutdown(grace);
            PollDrain(Clock::now() + grace, /*forced=*/false);
        });
}

void EventLoop::PollDrain(Clock::time_point deadline, bool forced)
{
    using namespace std::chrono_literals;
    if (table_->Live() == 0)
    {
        Quit();
        return;
    }
    if (Clock::now() >= deadline)
    {
        if (forced)
        {
            LOG_ERROR("EventLoop 停机：强关之后连接仍未清空，直接停 loop");
            Quit();
            return;
        }
        LOG_WARN("EventLoop 停机：优雅期内连接没有走完，强关剩余连接");
        CloseAllConnections();
        deadline = Clock::now() + 2000ms; // 强关之后等 OnClosed 跑完的上限
        forced = true;
    }
    RunAfter(1ms, [this, deadline, forced] { PollDrain(deadline, forced); });
}

EventLoop::~EventLoop()
{
    ReleaseLoopThread();
    if (registered_)
        GroupRegistry::Global().Unregister(options_.group_id);
}

int EventLoop::Init(const EventLoopOptions& options)
{
    if (options.max_connections == 0 || options.max_connections > ConnectionTable::kMaxCapacity)
        return EINVAL;
    return InitWith(options, Poller::Create(options.poller));
}

int EventLoop::InitWithPollerForTest(const EventLoopOptions& options, std::unique_ptr<Poller> poller)
{
    if (options.max_connections == 0 || options.max_connections > ConnectionTable::kMaxCapacity)
        return EINVAL;
    return InitWith(options, std::move(poller));
}

int EventLoop::InitWith(const EventLoopOptions& options, std::unique_ptr<Poller> poller)
{
    if (const int e = poller->Init(); e != 0)
        return e;
    options_ = options;
    // 用户自己持有的单个 loop 在注册表里占一项，连接才有可以跨线程 Send 的句柄（loop 下标恒为 0）。
    if (options_.driven_by_caller && options_.group_id == EventLoopOptions::kNoGroup)
    {
        std::uint32_t id = 0;
        if (const int e = GroupRegistry::Global().RegisterLoop(this, id); e != 0)
            return e;
        options_.group_id = id;
        options_.index = 0;
        registered_ = true;
    }
    table_ = std::make_unique<ConnectionTable>(options.max_connections);
    poller_ = std::move(poller);
    return 0;
}

// ---- 线程 ----

namespace
{
// 当前线程正在驱动的 loop。InLoopThread 的快路径只需要一次 TLS 读加一次比较（muduo 同款）；
// 比 std::this_thread::get_id()（要调 pthread_self）与原子读省约 10 条指令，Send 每次都会检查。
thread_local const EventLoop* t_running_loop = nullptr;
} // namespace

void EventLoop::BindLoopThread()
{
    // 快路径：本线程已经在驱动本 loop（每轮 RunOnce 都走这里，一次 TLS 读加一次比较）。
    if (t_running_loop == this)
        return;
    if (t_running_loop != nullptr)
        LOG_FATAL("一个线程只能驱动一个 EventLoop：本线程已经在驱动另一个，先让它 Run 返回或销毁");
    const auto self = std::this_thread::get_id();
    const auto cur = loop_tid_.load(std::memory_order_relaxed);
    if (cur != std::thread::id{} && cur != self)
        LOG_FATAL("EventLoop 被第二个线程驱动（Run / RunOnce 只能在同一个线程上调用）");
    loop_tid_.store(self, std::memory_order_relaxed);
    t_running_loop = this;
}

void EventLoop::ReleaseLoopThread() noexcept
{
    if (t_running_loop != this)
        return;
    t_running_loop = nullptr;
    loop_tid_.store(std::thread::id{}, std::memory_order_relaxed);
}

bool EventLoop::RunningInThisThread() const noexcept { return t_running_loop == this; }

bool EventLoop::InLoopThread() const noexcept
{
    if (t_running_loop == this)
        return true;
    const auto tid = loop_tid_.load(std::memory_order_relaxed);
    return tid == std::thread::id{} || tid == std::this_thread::get_id(); // 未开始运行：装配阶段，不限线程
}

void EventLoop::AssertInLoopThread() const
{
    if (!InLoopThread())
        LOG_FATAL("在错误的线程上使用了只能在 loop 线程使用的对象（IConnection& / EventLoop）");
}

// ---- 跨线程投递与唤醒 ----

void EventLoop::Post(std::move_only_function<void()> fn)
{
    Task t;
    t.kind = Task::Kind::Call;
    t.fn = std::make_unique<std::move_only_function<void()>>(std::move(fn));
    tasks_.Enqueue(std::move(t));
    Wake();
}

void EventLoop::PostOp(Op op, ConnectionHandle handle, std::uint32_t arg, SharedBuffer payload)
{
    Task t;
    t.kind = Task::Kind::Conn;
    t.op = op;
    t.arg = arg;
    t.handle = handle;
    t.payload = std::move(payload);
    tasks_.Enqueue(std::move(t));
    Wake();
}

void EventLoop::Quit()
{
    // 走任务队列而不是改标志位：标志位不受"睡前复查"保护，会丢唤醒。
    Task t;
    t.kind = Task::Kind::Quit;
    tasks_.Enqueue(std::move(t));
    Wake();
}

int EventLoop::CallSync(std::move_only_function<int()> fn)
{
    // 只认"确实正在这个 loop 的线程里"，不能用 InLoopThread()：它对"loop 还没开始运行"一律放行（装配阶段的宽松语义），
    // 而 group 的线程已经创建、只是还没跑到第一轮时，调用线程会被误判成 loop 线程。
    if (t_running_loop == this)
        return fn();
    // 用户自己驱动、此刻没有线程在驱动：持有线程就是 loop 线程（装配阶段或已停止）。
    if (options_.driven_by_caller && loop_tid_.load(std::memory_order_relaxed) == std::thread::id{})
        return fn();
    // 用 mutex + condition_variable 而不是 std::latch：latch 的阻塞慢路径在 libstdc++.so 里走 futex，没有插桩，
    // 等待线程真的阻塞时（机器忙、回调慢）TSan 看不到回调线程 → 本线程的 happens-before，会对回调里写过、
    // 返回后又读的一切（rc、Endpoint、选项、Acceptor……）报数据竞争，并因为拉起符号化进程多出两个 fd 而让 LeakCheck abort。
    // pthread 的 mutex / cond 是 TSan 建模过的。行为与 latch 一致。
    struct Waiter
    {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        int rc = 0;
    } w;
    Post(
        [&]
        {
            const int r = fn();
            // 通知放在锁里：waiter 在栈上，等待线程拿到锁之前不会返回销毁它，所以这里 notify 时它还活着。
            const std::lock_guard lk(w.mu);
            w.rc = r;
            w.done = true;
            w.cv.notify_one();
        });
    std::unique_lock lk(w.mu);
    w.cv.wait(lk, [&] { return w.done; });
    return w.rc;
}

void EventLoop::Wake()
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (sleeping_.exchange(false, std::memory_order_seq_cst))
        poller_->Wake();
}

// ---- 定时器 ----

EventLoop::TimerId EventLoop::RunAt(Clock::time_point when, std::move_only_function<void()> fn)
{
    AssertInLoopThread();
    const TimerId id = next_timer_id_++;
    timers_.push_back(Timer{when, id, std::move(fn)});
    std::push_heap(timers_.begin(), timers_.end(), &EventLoop::TimerLater);
    live_timers_.insert(id);
    return id;
}

EventLoop::TimerId EventLoop::RunAfter(Clock::duration delay, std::move_only_function<void()> fn)
{
    return RunAt(Now() + delay, std::move(fn));
}

void EventLoop::Cancel(TimerId id)
{
    AssertInLoopThread();
    live_timers_.erase(id); // 堆里的残留在到期或取堆顶时惰性清掉
}

void EventLoop::DropCancelledTimers()
{
    while (!timers_.empty() && live_timers_.count(timers_.front().id) == 0)
    {
        std::pop_heap(timers_.begin(), timers_.end(), &EventLoop::TimerLater);
        timers_.pop_back();
    }
}

int EventLoop::NextTimeoutMs(int timeout_ms)
{
    DropCancelledTimers();
    if (timers_.empty())
        return timeout_ms;
    const auto now = Now();
    const auto due = timers_.front().when;
    const auto ms = due <= now ? 0 : std::chrono::ceil<std::chrono::milliseconds>(due - now).count();
    const int until = static_cast<int>(std::min<long long>(ms, INT_MAX));
    return timeout_ms < 0 ? until : std::min(timeout_ms, until);
}

void EventLoop::RunTimers()
{
    if (timers_.empty())
        return;
    const auto now = Now();
    for (;;)
    {
        DropCancelledTimers();
        if (timers_.empty() || timers_.front().when > now)
            return;
        std::pop_heap(timers_.begin(), timers_.end(), &EventLoop::TimerLater);
        Timer t = std::move(timers_.back());
        timers_.pop_back();
        live_timers_.erase(t.id);
        t.fn();
    }
}

// ---- 连接持有与回收 ----

void EventLoop::QueueClose(std::uint32_t slot) { closing_slots_.push_back(slot); }

void EventLoop::ProcessClosing()
{
    // OnClosed 里可能又关闭别的连接，所以循环到列表为空。
    while (!closing_slots_.empty())
    {
        std::vector<std::uint32_t> batch;
        batch.swap(closing_slots_);
        for (const std::uint32_t slot : batch)
            table_->At(slot)->NotifyClosed();
        for (const std::uint32_t slot : batch)
            table_->Reclaim(slot); // 销毁连接（fd 随之关闭），槽的 generation + 1
    }
}

// ---- 空闲检测 ----

void EventLoop::ArmIdleScan()
{
    if (idle_timer_ == 0)
        idle_timer_ = RunAfter(kIdleScanInterval, [this] { ScanIdle(); });
}

void EventLoop::RegisterIdle(std::uint32_t slot, std::uint32_t timeout_ms)
{
    AssertInLoopThread();
    auto& e = table_->idle(slot);
    cached_now_ = Now();
    e.last_active = cached_now_;
    e.timeout_ms = timeout_ms;
    e.paused = false;
    ++idle_active_;
    ArmIdleScan();
}

void EventLoop::UnregisterIdle(std::uint32_t slot)
{
    auto& e = table_->idle(slot);
    if (e.timeout_ms == 0)
        return;
    e.timeout_ms = 0;
    --idle_active_; // 扫描定时器下次触发时发现没有登记的连接，就不再重装
}

void EventLoop::SetIdlePaused(std::uint32_t slot, bool paused)
{
    auto& e = table_->idle(slot);
    if (e.timeout_ms == 0)
        return;
    e.paused = paused;
    if (!paused)
        e.last_active = Now(); // 恢复读时重新计时：过载期间的暂停不算空闲
}

void EventLoop::ScanIdle()
{
    idle_timer_ = 0;
    if (idle_active_ == 0)
        return;
    const auto now = Now();
    const std::uint32_t cap = table_->capacity();
    const std::uint32_t chunk = (cap + kIdleScanSlices - 1) / kIdleScanSlices;
    for (std::uint32_t i = 0; i < chunk; ++i)
    {
        const std::uint32_t slot = idle_cursor_;
        if (++idle_cursor_ == cap)
            idle_cursor_ = 0;
        const auto& e = table_->idle(slot);
        if (e.timeout_ms == 0 || e.paused || now - e.last_active < std::chrono::milliseconds(e.timeout_ms))
            continue;
        if (IConnection* c = table_->At(slot))
            c->CloseIdle();
    }
    ArmIdleScan();
}

// ---- 停机 ----

EventLoop::HookId EventLoop::AddShutdownHook(std::move_only_function<void()> fn)
{
    AssertInLoopThread();
    const HookId id = next_hook_id_++;
    hooks_.emplace_back(id, std::move(fn));
    return id;
}

void EventLoop::RemoveShutdownHook(HookId id)
{
    AssertInLoopThread();
    std::erase_if(hooks_, [id](const auto& h) { return h.first == id; });
}

void EventLoop::BeginShutdown(std::chrono::milliseconds grace)
{
    AssertInLoopThread();
    shutting_down_.store(true, std::memory_order_relaxed);
    // 钩子先搬出来再跑：钩子里调 RemoveShutdownHook 不会破坏正在遍历的容器。
    auto hooks = std::move(hooks_);
    hooks_.clear();
    for (auto& h : hooks)
        h.second();
    table_->ForEachConnection(
        [&](IConnection& c)
        {
            if (grace.count() == 0)
                c.Close();
            else
                c.CloseGracefully(grace);
        });
    shutdown_started_.store(true, std::memory_order_release);
}

void EventLoop::CloseAllConnections()
{
    AssertInLoopThread();
    table_->ForEachConnection([](IConnection& c) { c.Close(); });
}

// ---- 主循环 ----

std::size_t EventLoop::RunSendRun(std::size_t i, std::size_t n)
{
    const ConnectionHandle h = task_batch_[i].handle;
    std::size_t k = 0;
    std::size_t j = i;
    for (; j < n && k < kMaxSendBatch && IsSendTo(task_batch_[j], h); ++j)
        send_batch_[k++] = std::move(task_batch_[j].payload);
    // 第二道校验同 RunTask：句柄在投递之后、执行之前可能已经换代，迟到的任务丢弃。
    if (IConnection* c = table_->Current(h.slot(), h.generation()))
        c->SendBatchFromTask(std::span<SharedBuffer>(send_batch_.data(), k));
    for (std::size_t x = 0; x < k; ++x)
        send_batch_[x] = SharedBuffer{}; // 连接已关闭时没人接管：别让缓冲多活一轮
    return j;
}

void EventLoop::RunTask(Task& t)
{
    switch (t.kind)
    {
        case Task::Kind::Call:
            (*t.fn)();
            break;
        case Task::Kind::Quit:
            quit_ = true;
            break;
        case Task::Kind::Conn:
        {
            // 第二道校验：句柄在投递之后、执行之前可能已经换代，迟到的任务丢弃（payload 随 t 释放）。
            IConnection* c = table_->Current(t.handle.slot(), t.handle.generation());
            if (c == nullptr)
                break;
            switch (t.op)
            {
                case Op::Send:
                    c->SendFromTask(std::move(t.payload));
                    break;
                case Op::Close:
                    c->CloseFromTask(static_cast<CloseReason>(t.arg));
                    break;
                case Op::CloseGracefully:
                    c->CloseGracefully(std::chrono::milliseconds(t.arg));
                    break;
                case Op::PauseRead:
                    c->PauseRead();
                    break;
                case Op::ResumeRead:
                    c->ResumeRead();
                    break;
            }
            break;
        }
    }
}

void EventLoop::RunTasks(std::size_t n)
{
    // n 是睡前复查已经取出来的那一批（可能为 0）；之后继续取，直到队列空或达到本轮上限。
    // 上限防止任务不断再投递任务而饿死 IO；剩下的留给下一轮——下一轮睡前复查会取到它们，不会睡着。
    for (int round = 0;; ++round)
    {
        for (std::size_t i = 0; i < n; ++i)
        {
            const Task& cur = task_batch_[i];
            if (cur.kind == Task::Kind::Conn && cur.op == Op::Send && i + 1 < n && IsSendTo(task_batch_[i + 1], cur.handle))
            {
                i = RunSendRun(i, n) - 1;
                continue;
            }
            Task t = std::move(task_batch_[i]);
            RunTask(t);
        }
        if (round >= kMaxExtraTaskBatches)
            return;
        n = tasks_.TryDequeueBulk(task_batch_.begin(), kTaskBatch);
        if (n == 0)
            return;
    }
}

void EventLoop::RunOnce(int timeout_ms)
{
    BindLoopThread();
    iterations_.fetch_add(1, std::memory_order_relaxed);

    // 睡前：先声明"我要睡了"，再复查队列。复查取出了任务就不睡，只做一次非阻塞的 epoll_wait。
    sleeping_.store(true, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const std::size_t pending = tasks_.TryDequeueBulk(task_batch_.begin(), kTaskBatch);
    const int wait_ms = pending > 0 ? 0 : NextTimeoutMs(timeout_ms);

    (void)poller_->Wait(wait_ms);
    // 无论被什么唤醒，醒来先清标志，再（在分发到唤醒源时）读空唤醒计数。
    sleeping_.store(false, std::memory_order_seq_cst);

    // lag 量的是真实耗时，所以不用可注入的假时钟。
    const auto busy_start = Clock::now();
    if (idle_active_ > 0)
        cached_now_ = Now();

    poller_->Dispatch();

    RunTasks(pending);
    RunTimers();
    ProcessClosing();

    const auto lag = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - busy_start).count());
    if (lag > stats_.max_lag_ns.load(std::memory_order_relaxed))
        stats_.max_lag_ns.store(lag, std::memory_order_relaxed);
}

void EventLoop::Run()
{
    while (!quit_)
        RunOnce(-1);

    // Quit 只保证本生产者顺序；停机期间其它生产者可能在最后一轮 dequeue 快照后投递任务。
    // 把已排队的调用任务（Post / CallSync）处理完，才能兑现“已投递任务在 Run 返回前执行”，也让跨 loop 的排空任务先于线程退出，
    // 等着 CallSync 的线程也不会被丢下。
    // 连接操作任务（ConnectionHandle 的 Send / Close ……）不再执行直接丢弃：退出时剩下的连接马上随 loop 销毁（不回调 OnClosed），
    // 这些操作已经没有意义；而别的线程如果还在持续 Send，每条都是一个任务，不丢的话队列永远清不空、loop 退不出去
    // （chaos 测试在 tsan 加压下 Shutdown(1s) 花了 30 ~ 47 秒）。
    for (;;)
    {
        const std::size_t n = tasks_.TryDequeueBulk(task_batch_.begin(), kTaskBatch);
        if (n == 0)
            break;
        for (std::size_t i = 0; i < n; ++i)
        {
            Task t = std::move(task_batch_[i]);
            if (t.kind != Task::Kind::Conn)
                RunTask(t);
        }
        ProcessClosing();
    }
    // 已停止：之后没有线程会执行任务了，句柄必须解析不到。否则 ConnectionHandle::Send 能成功入队、永远没人执行，却返回 Ok，
    // 调用方以为发出去了（group 的 Shutdown 同样在结束时注销，这里是用户自己驱动的 loop）。quit_ 不会清除，Run 本来就不能再进。
    if (registered_)
    {
        GroupRegistry::Global().Unregister(options_.group_id);
        registered_ = false;
    }
    ReleaseLoopThread(); // 已停止：绑定解除，归持有线程所有
}

} // namespace breeze
