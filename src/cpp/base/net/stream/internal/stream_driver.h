// 字节流连接的 fd IO 层（就绪式后端共用，只经 EventLoop::Watch 登记、只用 POLL* 位，换 epoll / poll 不用改）。
// 持有：fd、事件源（Channel）、是否已登记、是否关注可写；提供：登记 / 关注事件、非阻塞读写、半关闭、取 socket 错误、
// 以及 HUP → ERR → IN/RDHUP → OUT 的事件分发。不持有：出站队列、帧头、水位、消息记账、关闭策略——那些是协议核心
// （StreamConnection）的事，driver 看不见业务消息、TLS 内容或慢消费者策略。
//
// 值类型，内嵌在 StreamConnection 里紧跟 vptr：24 字节（Channel 16 + fd 4 + 两个标志 2，补齐到 8），
// 其后的热字段偏移与拆出之前完全一致。热函数都是内联的，调用点生成的代码与原来直接写系统调用一致。
//
// 它是“就绪式后端共用的 fd IO 层”，不是完成式后端（io_uring / IOCP）的扩展缝：核心写路径本身是就绪式的
// （写 → WouldBlock → 关注可写），完成式后端要提供自己的叶子连接类，见计划 §1.4。

#pragma once

#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "base/net/loop/channel.h"
#include "base/net/loop/event_loop.h"
#include "base/net/socket/unique_fd.h"

namespace breeze
{

class StreamDriver
{
public:
    explicit StreamDriver(UniqueFd fd) noexcept
        : fd_(std::move(fd))
    {
    }

    StreamDriver(const StreamDriver&) = delete;
    StreamDriver& operator=(const StreamDriver&) = delete;

    // 把事件入口绑定到拥有者的成员函数 Fn（拥有者的 OnEvents 里转交给 Dispatch）。构造之后、Attach 之前调用一次。
    template <class Owner, void (Owner::*Fn)(std::uint32_t)>
    void Bind(Owner* owner) noexcept
    {
        source_ = Channel::Of<Owner, Fn>(owner);
    }

    int fd() const noexcept { return fd_.get(); }
    bool attached() const noexcept { return attached_; }
    bool want_write() const noexcept { return want_write_; }

    // ---- 登记与关注事件 ----

    // 登记 fd，关注可读与对端半关闭（水平触发）。返回 errno：登记失败是可恢复的资源耗尽，调用方只关这一条连接。
    [[nodiscard]] int Attach(EventLoop& loop)
    {
        const int e = loop.Watch(fd_.get(), POLLIN | POLLRDHUP, source_);
        if (e == 0)
            attached_ = true;
        return e;
    }

    // 注销。已登记才做，重复调用是空操作。
    void Detach(EventLoop& loop)
    {
        if (!attached_)
            return;
        loop.Unwatch(fd_.get(), source_);
        attached_ = false;
    }

    // 写兴趣变化。关注集由两个独立的开关合成：读（paused = 暂停读则摘掉）与写（队列非空才有）。
    // 暂停时连 POLLRDHUP 一起摘：它水平触发，对端半关闭后会一直就绪，保留着就是空转。
    // POLLERR / POLLHUP 不需要订阅，内核总会报，所以暂停的连接遇到 RST 照样被关掉。
    // 未登记、或写兴趣没有变化，是空操作。
    void SetWriteInterest(EventLoop& loop, bool want, bool paused)
    {
        if (want == want_write_ || !attached_)
            return;
        want_write_ = want;
        ApplyInterest(loop, paused);
    }

    // 读兴趣变化（PauseRead / ResumeRead）后重新合成关注集。未登记是空操作。
    void ApplyInterest(EventLoop& loop, bool paused)
    {
        if (!attached_)
            return;
        std::uint32_t ev = paused ? 0u : static_cast<std::uint32_t>(POLLIN | POLLRDHUP);
        if (want_write_)
            ev |= POLLOUT;
        loop.Modify(fd_.get(), ev, source_);
    }

    // ---- 非阻塞收发 ----

    // 读一次，被信号打断就重试。返回读到的字节数（0 = 对端关闭）；出错返回 -1，errno 有效（EAGAIN / EWOULDBLOCK = 暂时没有数据）。
    ssize_t Read(std::byte* buf, std::size_t len) noexcept
    {
        ssize_t n;
        do
        {
            n = ::read(fd_.get(), buf, len);
        } while (n < 0 && errno == EINTR);
        return n;
    }

    // 写出 iov。返回写出的字节数（0 = 内核缓冲满了）；出错返回 -1，errno 有效。
    // 用 sendmsg + MSG_NOSIGNAL 而不是 writev：对端已关闭时 writev 会向进程发 SIGPIPE，库不该替使用方改信号处置。
    ssize_t WriteV(iovec* iov, int cnt) noexcept
    {
        msghdr msg{};
        msg.msg_iov = iov;
        msg.msg_iovlen = static_cast<std::size_t>(cnt);
        for (;;)
        {
            const ssize_t n = ::sendmsg(fd_.get(), &msg, MSG_NOSIGNAL);
            if (n >= 0)
                return n;
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            return -1;
        }
    }

    // 一次 send，不带重试：返回 ::send 的结果，errno 有效。flags 由调用方给——MSG_NOSIGNAL 必带（理由同 WriteV），
    // “尽力而为”的写（关闭之前写 TLS alert）另加 MSG_DONTWAIT。给已经有连续字节的 pipeline 用（分层连接的密文）。
    ssize_t Send(const std::byte* data, std::size_t len, int flags) noexcept { return ::send(fd_.get(), data, len, flags); }

    // 半关闭写方向。成功、或对端已经断了（ENOTCONN，随后的 HUP / ERR 会收尾）返回 0，否则返回 errno。
    int ShutdownWrite() noexcept
    {
        if (::shutdown(fd_.get(), SHUT_WR) != 0 && errno != ENOTCONN)
            return errno;
        return 0;
    }

    // 取走并清除 socket 错误（SO_ERROR）；getsockopt 自己失败时返回它的 errno。
    int TakeError() noexcept
    {
        int err = 0;
        socklen_t len = sizeof(err);
        if (::getsockopt(fd_.get(), SOL_SOCKET, SO_ERROR, &err, &len) != 0)
            return errno;
        return err;
    }

    // ---- 事件分发 ----

    // 优先顺序：HUP（无 IN）→ ERR → IN/RDHUP → OUT；读回调之后连接若已被关闭就不再写。
    // 内联进各 pipeline 的 OnEvents（Plain / Layered 各实例化一份，与原来手写的两份函数体逐字一致）。
    // Core 需要提供：Closed()、OnHangup()、OnSocketError(int)、HandleRead()、HandleWrite()。
    template <class Core>
    [[gnu::always_inline]] void Dispatch(Core& core, std::uint32_t events)
    {
        // 同一轮里本连接可能已经在别的回调里被关闭：对象还在（延后销毁），但不再处理任何事件。
        if (core.Closed())
            return;
        if ((events & POLLHUP) && !(events & POLLIN))
        {
            core.OnHangup();
            return;
        }
        if (events & POLLERR)
        {
            core.OnSocketError(TakeError());
            return;
        }
        if (events & (POLLIN | POLLRDHUP))
            core.HandleRead();
        if (!core.Closed() && (events & POLLOUT))
            core.HandleWrite();
    }

private:
    Channel source_;
    UniqueFd fd_;
    bool attached_ = false;   // 是否已登记
    bool want_write_ = false; // 关注事件里是否带 POLLOUT
};

static_assert(sizeof(StreamDriver) == 24, "StreamDriver 的大小变了：StreamConnection 的热区布局要重新核对");

} // namespace breeze
