// 已连接 socket 的非阻塞收发：对 read / sendmsg / send / shutdown / getsockopt 的薄封装（对应 muduo 的 sockets:: 一组函数）。
// 都是内联的，热路径调用点生成的代码与直接写系统调用一致。协议核心（StreamConnection 等）经它们收发，
// 不直接写 ::read / ::send，由 tools/check_net_layering.py 守着。

#pragma once

#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>

namespace breeze
{
namespace sock
{

// 读一次，被信号打断就重试。返回读到的字节数（0 = 对端关闭）；出错返回 -1，errno 有效（EAGAIN / EWOULDBLOCK = 暂时没有数据）。
inline ssize_t Read(int fd, std::byte* buf, std::size_t len) noexcept
{
    ssize_t n;
    do
    {
        n = ::read(fd, buf, len);
    } while (n < 0 && errno == EINTR);
    return n;
}

// 写出 iov。返回写出的字节数（0 = 内核缓冲满了）；出错返回 -1，errno 有效。
// 用 sendmsg + MSG_NOSIGNAL 而不是 writev：对端已关闭时 writev 会向进程发 SIGPIPE，库不该替使用方改信号处置。
inline ssize_t WriteV(int fd, iovec* iov, int cnt) noexcept
{
    msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = static_cast<std::size_t>(cnt);
    for (;;)
    {
        const ssize_t n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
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
inline ssize_t Send(int fd, const std::byte* data, std::size_t len, int flags) noexcept
{
    return ::send(fd, data, len, flags);
}

// 半关闭写方向。成功、或对端已经断了（ENOTCONN，随后的 HUP / ERR 会收尾）返回 0，否则返回 errno。
inline int ShutdownWrite(int fd) noexcept
{
    if (::shutdown(fd, SHUT_WR) != 0 && errno != ENOTCONN)
        return errno;
    return 0;
}

// 取走并清除 socket 错误（SO_ERROR）；getsockopt 自己失败时返回它的 errno。
inline int TakeError(int fd) noexcept
{
    int err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
        return errno;
    return err;
}

} // namespace sock
} // namespace breeze
