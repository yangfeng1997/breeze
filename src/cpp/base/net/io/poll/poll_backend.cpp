#include "base/net/io/poll/poll_backend.h"

#include <fcntl.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <utility>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"

namespace breeze
{

int PollBackend::Init()
{
    UniqueFd wake(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!wake.valid())
        return errno;
    wakefd_ = std::move(wake);
    wake_source_ = EventSource::Of<PollBackend, &PollBackend::OnWakeEvent>(this);
    if (const int e = Watch(wakefd_.get(), POLLIN, wake_source_); e != 0)
    {
        wakefd_.reset();
        return e;
    }
    return 0;
}

int PollBackend::Wait(int timeout_ms)
{
    ready_.clear();
    const int n = ::poll(pfds_.data(), static_cast<nfds_t>(pfds_.size()), timeout_ms);
    if (n <= 0)
        return 0; // 超时、或被信号打断（-1 / EINTR）：当作没有事件，下一轮再等
    for (std::size_t i = 0; i < pfds_.size();)
    {
        const pollfd& p = pfds_[i];
        if (p.revents == 0)
        {
            ++i;
            continue;
        }
        if ((p.revents & POLLNVAL) != 0)
        {
            // 已登记的 fd 被关闭了却没有 Unwatch：拥有者违反了注销规则（epoll 靠 fd 关闭自动摘除，poll 不会）。
            // 摘掉这条登记；不碰 sources_[i]——它的拥有者可能已经销毁。
            LOG_ERROR("poll: 已登记的 fd={} 在 Unwatch 之前被关闭，摘除登记", p.fd);
            RemoveAt(i); // 最后一个条目换到了 i，下一轮循环还要检查它
            continue;
        }
        ready_.push_back(ReadyEvent{sources_[i], static_cast<std::uint32_t>(p.revents)});
        ++i;
    }
    return static_cast<int>(ready_.size());
}

void PollBackend::Dispatch()
{
    // 遍历的是 Wait 时收集的 ready_，回调里的 Watch / Unwatch 只改 pfds_ / sources_，不影响它。
    // armed 在每个事件分发前检查：同一批里先到的回调可能已经 Unwatch 了它；回调返回后不再访问 src。
    for (std::size_t i = 0; i < ready_.size(); ++i)
    {
        EventSource* src = ready_[i].source;
        if (src->armed())
            src->Invoke(ready_[i].events);
    }
    ready_.clear();
}

void PollBackend::Wake() noexcept
{
    const std::uint64_t one = 1;
    if (::write(wakefd_.get(), &one, sizeof(one)) != static_cast<ssize_t>(sizeof(one)) && errno != EAGAIN)
        LOG_FATAL("eventfd 写失败 errno={}", errno);
}

void PollBackend::OnWakeEvent(std::uint32_t) noexcept
{
    std::uint64_t v;
    (void)!::read(wakefd_.get(), &v, sizeof(v));
}

int PollBackend::Watch(int fd, std::uint32_t events, EventSource& src)
{
    if (fd < 0 || ::fcntl(fd, F_GETFD) < 0)
        return EBADF; // 与 epoll_ctl(ADD) 一致
    if (index_.contains(fd))
        return EEXIST; // 同一个 fd 不能重复登记（换拥有者要先 Unwatch）
    pollfd p{};
    p.fd = fd;
    p.events = static_cast<short>(events);
    index_.emplace(fd, pfds_.size());
    pfds_.push_back(p);
    sources_.push_back(&src);
    src.Arm();
    return 0;
}

void PollBackend::Modify(int fd, std::uint32_t events, EventSource& src)
{
    const auto it = index_.find(fd);
    if (it == index_.end())
        LOG_FATAL("poll Modify 一个没有登记的 fd={}", fd);
    pfds_[it->second].events = static_cast<short>(events);
    sources_[it->second] = &src;
}

void PollBackend::Unwatch(int fd, EventSource& src)
{
    src.Disarm(); // 先失效：之后本轮同一批里残留的该源事件被 Dispatch 丢弃
    const auto it = index_.find(fd);
    if (it == index_.end())
        LOG_FATAL("poll Unwatch 一个没有登记的 fd={}", fd);
    RemoveAt(it->second);
}

void PollBackend::RemoveAt(std::size_t index)
{
    index_.erase(pfds_[index].fd);
    const std::size_t last = pfds_.size() - 1;
    if (index != last)
    {
        pfds_[index] = pfds_[last];
        sources_[index] = sources_[last];
        index_[pfds_[index].fd] = index;
    }
    pfds_.pop_back();
    sources_.pop_back();
}

void PollBackend::InjectBatchForTest(const ReadyEvent* batch, std::size_t n) { ready_.assign(batch, batch + n); }

} // namespace breeze
