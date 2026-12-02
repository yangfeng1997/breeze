// 网络库测试共用的小工具（只给 *_test.cpp 用，不进库）：CHECK、带超时的等待、fd / 线程泄漏检查、阻塞风格的测试客户端。
// 无测试框架依赖：失败即 abort，并发用例带超时，卡死也会 abort 而不是挂住 ctest。

#pragma once

#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/buffer/buffer.h"
#include "base/buffer/shared_buffer.h"
#include "base/net/codec/length_prefix_codec.h"
#include "base/net/connection/connection_handler_interface.h"
#include "base/net/connection/connection_interface.h"
#include "base/net/endpoint/endpoint.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/stream/internal/stream_socket.h"

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__);                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

namespace breeze::testing
{

using namespace std::chrono_literals;

constexpr auto kWait = 10s;

template <typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout = kWait)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(200us);
    }
    return true;
}

inline SharedBuffer Buf(std::string_view s)
{
    return SharedBuffer::CopyFrom({reinterpret_cast<const std::byte*>(s.data()), s.size()});
}

inline std::string Str(std::span<const std::byte> b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

// 回显：EventRecorder::on_message 的常用实现，用视图版 Send 直接从读缓冲写回。
inline void Echo(IConnection& c, std::string_view sv) { (void)c.Send(std::as_bytes(std::span(sv))); }

// 临时目录，放 UDS 的 socket 文件；析构时清掉里面的文件与目录本身。
class TempDir
{
public:
    TempDir()
    {
        char tmpl[] = "/tmp/breeze-net-XXXXXX";
        const char* p = ::mkdtemp(tmpl);
        CHECK(p != nullptr);
        path_ = p;
    }
    ~TempDir()
    {
        if (DIR* d = ::opendir(path_.c_str()))
        {
            while (const dirent* e = ::readdir(d))
            {
                if (e->d_name[0] != '.')
                    ::unlink((path_ + "/" + e->d_name).c_str());
            }
            ::closedir(d);
        }
        ::rmdir(path_.c_str());
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::string& path() const { return path_; }
    Endpoint Unix(const std::string& name) const
    {
        const auto ep = Endpoint::Unix(path_ + "/" + name);
        CHECK(ep.has_value());
        return *ep;
    }

private:
    std::string path_;
};

// 堵住 loop 线程直到 Open()（或析构）：此后经句柄的 Send / Close 都排在任务队列里，放开时被同一批取走
// （一批最多 64 个任务）。测批内合并（相邻的同连接 Send）用：它保证这些 Send 确定地凑在同一批里。
class LoopGate
{
public:
    explicit LoopGate(EventLoop& loop)
    {
        loop.Post(
            [this, f = release_.get_future().share()]
            {
                started_.store(true);
                f.wait();
            });
        CHECK(WaitUntil([&] { return started_.load(); }));
    }
    ~LoopGate() { Open(); }
    void Open()
    {
        if (!opened_)
        {
            opened_ = true;
            release_.set_value();
        }
    }

private:
    std::promise<void> release_;
    std::atomic<bool> started_{false};
    bool opened_ = false;
};

// 在 loop 线程上执行 fn 并等它跑完（loop 已经在运行时，Acceptor::Listen 之类只能在 loop 线程调用）。
inline void RunOnLoop(EventLoop& loop, std::function<void()> fn)
{
    std::atomic<bool> done{false};
    loop.Post(
        [&]
        {
            fn();
            done.store(true);
        });
    CHECK(WaitUntil([&] { return done.load(); }));
}

inline int CountEntries(const char* dir)
{
    int n = 0;
    if (DIR* d = ::opendir(dir))
    {
        while (::readdir(d) != nullptr)
            ++n;
        ::closedir(d);
    }
    return n;
}

// TSan 在进程里第一次 pthread_create 时才懒启动自己的后台线程，之后常驻到进程结束。
// 不先把它拉起来，第一个 LeakCheck 作用域里创建的线程会连带它一起被算成“线程泄漏”（tsan 预设下 4 个用例因此 abort）。
// 只预热运行时自己的线程，不放宽任何泄漏判定。
inline void WarmUpSanitizerRuntime()
{
#if defined(__SANITIZE_THREAD__)
    static const bool warmed = (std::thread([] {}).join(), true);
    (void)warmed;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
    static const bool warmed = (std::thread([] {}).join(), true);
    (void)warmed;
#endif
#endif
}

// 作用域里不能多出 fd / 线程：没有泄漏。线程退出到内核回收有一点延迟，所以两头都要等：
// - 开头：前一个作用域刚退出的线程可能还没被回收，等计数连续两次相同再记基线，否则结尾它没了、计数反而变少；
// - 结尾：只在"比基线多"时才算泄漏（变少不可能是本作用域泄漏的），等到不多于基线为止。
// 浸泡 / 加压下这个误报出现过：shm_channel_test 线程数 4 → 3，等满 10 秒后 abort。
inline int StableCount(const char* dir)
{
    int prev = CountEntries(dir);
    for (int i = 0; i < 100; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const int now = CountEntries(dir);
        if (now == prev)
            return now;
        prev = now;
    }
    return prev;
}

struct LeakCheck
{
    int fds = (WarmUpSanitizerRuntime(), StableCount("/proc/self/fd"));
    int threads = StableCount("/proc/self/task");
    ~LeakCheck()
    {
        const bool ok = WaitUntil([&] {
            return CountEntries("/proc/self/fd") <= fds && CountEntries("/proc/self/task") <= threads;
        });
        if (!ok)
        {
            std::fprintf(stderr,
                         "泄漏：fd %d → %d，线程 %d → %d\n",
                         fds,
                         CountEntries("/proc/self/fd"),
                         threads,
                         CountEntries("/proc/self/task"));
            std::abort();
        }
    }
};

// 线程安全地记录连接事件。可选的钩子在 IO 线程上、记录之后调用（要回显、要在回调里关连接 / 暂停读时用）。
// CheckInvariants 验证设计 §7 第 2 条：每条连接 OnConnected 先于一切，恰一个 OnClosed 且在最后一个 OnMessage 之后。
class EventRecorder final : public IConnectionHandler
{
public:
    struct Closed
    {
        ConnectionHandle handle;
        CloseReason reason;
        int err;
    };
    struct Message
    {
        ConnectionHandle handle;
        std::string payload;
    };

    std::function<void(IConnection&)> on_connected;
    std::function<void(IConnection&, std::string_view)> on_message;
    std::function<void(IConnection&, CloseReason)> on_closed;

    void OnConnected(IConnection& c) noexcept override
    {
        {
            const std::lock_guard lk(mu_);
            connected_.push_back(c.handle());
            seq_[c.handle()].push_back('C');
        }
        if (on_connected)
            on_connected(c);
    }
    void OnMessage(IConnection& c, std::span<const std::byte> payload) noexcept override
    {
        const std::string s = Str(payload);
        {
            const std::lock_guard lk(mu_);
            messages_.push_back({c.handle(), s});
            seq_[c.handle()].push_back('M');
        }
        if (on_message)
            on_message(c, s);
    }
    void OnClosed(IConnection& c, CloseReason r, int err) noexcept override
    {
        {
            const std::lock_guard lk(mu_);
            closed_.push_back({c.handle(), r, err});
            seq_[c.handle()].push_back('X');
        }
        if (on_closed)
            on_closed(c, r);
    }

    std::size_t connected_count() const
    {
        const std::lock_guard lk(mu_);
        return connected_.size();
    }
    std::size_t message_count() const
    {
        const std::lock_guard lk(mu_);
        return messages_.size();
    }
    std::size_t closed_count() const
    {
        const std::lock_guard lk(mu_);
        return closed_.size();
    }
    std::vector<std::string> payloads() const
    {
        const std::lock_guard lk(mu_);
        std::vector<std::string> out;
        for (const auto& m : messages_)
            out.push_back(m.payload);
        return out;
    }

    bool WasClosed(ConnectionHandle h) const
    {
        const std::lock_guard lk(mu_);
        for (const auto& c : closed_)
            if (c.handle == h)
                return true;
        return false;
    }

    ConnectionHandle WaitConnected(std::size_t i, std::chrono::milliseconds timeout = kWait) const
    {
        CHECK(WaitUntil([&] { return connected_count() > i; }, timeout));
        const std::lock_guard lk(mu_);
        return connected_[i];
    }
    Closed WaitClosed(std::size_t i, std::chrono::milliseconds timeout = kWait) const
    {
        CHECK(WaitUntil([&] { return closed_count() > i; }, timeout));
        const std::lock_guard lk(mu_);
        return closed_[i];
    }
    bool WaitMessages(std::size_t n, std::chrono::milliseconds timeout = kWait) const
    {
        return WaitUntil([&] { return message_count() >= n; }, timeout);
    }

    // 每条连接的事件序列必须匹配 C M* X?（X 至多一个，且最后）。
    void CheckInvariants() const
    {
        const std::lock_guard lk(mu_);
        for (const auto& [h, seq] : seq_)
        {
            CHECK(!seq.empty() && seq.front() == 'C');
            std::size_t closes = 0;
            for (std::size_t i = 0; i < seq.size(); ++i)
            {
                if (seq[i] == 'X')
                {
                    ++closes;
                    CHECK(i + 1 == seq.size()); // OnClosed 之后不再有该连接的任何回调
                }
            }
            CHECK(closes <= 1);
        }
    }

private:
    mutable std::mutex mu_;
    std::vector<ConnectionHandle> connected_;
    std::vector<Message> messages_;
    std::vector<Closed> closed_;
    std::unordered_map<ConnectionHandle, std::string> seq_; // 每条连接的事件序列：C / M / X
};

// 阻塞风格的测试客户端（LengthPrefixCodec 分帧），所有等待都带超时。
class TestClient
{
public:
    explicit TestClient(const Endpoint& ep)
    {
        CHECK(sock::CreateStreamSocket(ep, fd_) == 0);
        const int rc = sock::Connect(fd_.get(), ep);
        CHECK(rc == 0 || rc == EINPROGRESS);
        CHECK(Wait(POLLOUT, kWait));
        CHECK(sock::GetSocketError(fd_.get()) == 0);
    }

    int fd() const { return fd_.get(); }

    void SendAll(std::span<const std::byte> data)
    {
        std::size_t off = 0;
        while (off < data.size())
        {
            const ssize_t n = ::send(fd_.get(), data.data() + off, data.size() - off, MSG_NOSIGNAL);
            if (n > 0)
                off += static_cast<std::size_t>(n);
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                CHECK(Wait(POLLOUT, kWait));
            else
                CHECK(false);
        }
    }

    static std::vector<std::byte> Frame(std::string_view payload)
    {
        LengthPrefixCodec codec(16 * 1024 * 1024);
        std::array<std::byte, kMaxFrameHeaderSize> hdr{};
        const std::size_t n = codec.EncodeHeader(payload.size(), hdr);
        std::vector<std::byte> out(hdr.begin(), hdr.begin() + static_cast<std::ptrdiff_t>(n));
        for (const char c : payload)
            out.push_back(static_cast<std::byte>(c));
        return out;
    }

    void SendFrame(std::string_view payload)
    {
        const auto f = Frame(payload);
        SendAll(f);
    }

    std::string RecvFrame()
    {
        for (;;)
        {
            std::string out;
            std::size_t used = 0;
            const DecodeResult r = codec_.Decode(
                buf_.ReadableMut(),
                [&](std::span<const std::byte> p) { out.assign(reinterpret_cast<const char*>(p.data()), p.size()); },
                used);
            if (r == DecodeResult::Ok)
            {
                buf_.Consume(used);
                return out;
            }
            CHECK(r == DecodeResult::NeedMore);
            buf_.PrepareWrite(64 * 1024);
            const auto w = buf_.Writable();
            const ssize_t n = ::recv(fd_.get(), w.data(), w.size(), 0);
            if (n > 0)
                buf_.Commit(static_cast<std::size_t>(n));
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                CHECK(Wait(POLLIN, kWait));
            else
                CHECK(false && "RecvFrame：连接意外关闭");
        }
    }

    // 对端关闭（EOF 或 RST）返回 true；期间收到的数据丢弃。
    bool WaitClosed(std::chrono::milliseconds timeout = kWait)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        char junk[64 * 1024];
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (!Wait(POLLIN, 200ms))
                continue;
            const ssize_t n = ::recv(fd_.get(), junk, sizeof(junk), 0);
            if (n == 0)
                return true;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                return true; // ECONNRESET 等
        }
        return false;
    }

    // 让随后的 close 发 RST 而不是正常的 FIN。
    void ArmReset()
    {
        const linger lg{1, 0};
        CHECK(::setsockopt(fd_.get(), SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) == 0);
    }

    void Close() { fd_.reset(); }

    bool Wait(short events, std::chrono::milliseconds timeout)
    {
        pollfd p{fd_.get(), events, 0};
        return ::poll(&p, 1, static_cast<int>(timeout.count())) > 0;
    }

private:
    UniqueFd fd_;
    Buffer buf_;
    LengthPrefixCodec codec_{16 * 1024 * 1024};
};

// 构造时就已经 Start 的 EventLoopGroup：夹具把它声明在服务端成员前面，服务端构造时 group.LoopAt(0) 才有 loop 可取。
class StartedGroup : public EventLoopGroup
{
public:
    explicit StartedGroup(EventLoopGroupOptions options)
        : EventLoopGroup(options)
    {
        CHECK(Start() == 0);
    }
};

// 在回调里销毁自己所属的服务端 / 客户端的用例用：销毁动作经 Run 执行并计时，主线程用 Done 等它做完，Verify 核对"没有阻塞"。
// 销毁路径原先是同步的，在 loop 线程里会原地等一个只有自己能完成的排空（卡 2～5 秒），现在交给 loop 推迟销毁（loop/release_when.h）。
class DestroyProbe
{
public:
    // 只执行第一次（回调可能被多次触发）。
    template <class F>
    void Run(F&& destroy)
    {
        if (started_.exchange(true))
            return;
        const auto t0 = std::chrono::steady_clock::now();
        destroy();
        took_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    }
    bool Done() const { return took_ms_.load() >= 0; }
    void Verify(const char* name) const
    {
        std::fprintf(stderr, "  %-36s 销毁耗时 %ld ms%s\n", name, took_ms_.load(), took_ms_.load() > 1000 ? "   <== 原地等排空" : "");
        CHECK(Done() && took_ms_.load() < 1000);
    }

private:
    std::atomic<bool> started_{false};
    std::atomic<long> took_ms_{-1};
};

// 模块工厂在 App 线程里创建模块、测试线程随后读指针：指针本身要原子发布（否则 TSan 报竞争）。
template <class T>
class Published
{
public:
    Published& operator=(T* p)
    {
        p_.store(p, std::memory_order_release);
        return *this;
    }
    operator T*() const { return p_.load(std::memory_order_acquire); }
    T* operator->() const { return p_.load(std::memory_order_acquire); }

private:
    std::atomic<T*> p_{nullptr};
};

} // namespace breeze::testing
