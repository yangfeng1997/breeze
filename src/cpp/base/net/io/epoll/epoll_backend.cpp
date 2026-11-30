#include "base/net/io/epoll/epoll_backend.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <utility>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"

namespace breeze
{

// 驱动与连接只写 POLL*，这里原样透传给 epoll：两套位在 Linux 上必须同值。
static_assert(POLLIN == EPOLLIN && POLLOUT == EPOLLOUT && POLLERR == EPOLLERR && POLLHUP == EPOLLHUP &&
                  POLLRDHUP == EPOLLRDHUP,
              "POLL* 与 EPOLL* 不同值：EpollBackend 需要在这里翻译");

int EpollBackend::Init()
{
    UniqueFd ep(::epoll_create1(EPOLL_CLOEXEC));
    if (!ep.valid())
        return errno;
    UniqueFd wake(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!wake.valid())
        return errno;

    epfd_ = std::move(ep);
    wakefd_ = std::move(wake);
    wake_source_ = EventSource::Of<EpollBackend, &EpollBackend::OnWakeEvent>(this);
    if (const int e = Watch(wakefd_.get(), POLLIN, wake_source_); e != 0)
    {
        epfd_.reset();
        wakefd_.reset();
        return e;
    }
    return 0;
}

int EpollBackend::Wait(int timeout_ms)
{
    const int n = ::epoll_wait(epfd_.get(), events_.data(), kMaxEvents, timeout_ms);
    count_ = n > 0 ? n : 0; // 被信号打断（-1 / EINTR）当作没有事件，下一轮再等
    return count_;
}

void EpollBackend::Dispatch()
{
    const int n = std::exchange(count_, 0);
    for (int i = 0; i < n; ++i)
    {
        EventSource* src = static_cast<EventSource*>(events_[static_cast<std::size_t>(i)].data.ptr);
        // armed 在每个事件分发前检查：同一批里先到的回调可能已经 Unwatch 了它。回调返回后不再访问 src（它可能销毁了自己）。
        if (src->armed())
            src->Invoke(events_[static_cast<std::size_t>(i)].events);
    }
}

void EpollBackend::Wake() noexcept
{
    const std::uint64_t one = 1;
    if (::write(wakefd_.get(), &one, sizeof(one)) != static_cast<ssize_t>(sizeof(one)) && errno != EAGAIN)
        LOG_FATAL("eventfd 写失败 errno={}", errno);
}

void EpollBackend::OnWakeEvent(std::uint32_t) noexcept
{
    std::uint64_t v;
    // 水平触发下不读空会一直就绪、空转。非阻塞：已经被读空时得到 EAGAIN，忽略。
    (void)!::read(wakefd_.get(), &v, sizeof(v));
}

int EpollBackend::Watch(int fd, std::uint32_t events, EventSource& src)
{
    epoll_event ev{};
    ev.events = events;
    ev.data.ptr = &src;
    if (::epoll_ctl(epfd_.get(), EPOLL_CTL_ADD, fd, &ev) != 0)
        return errno;
    src.Arm();
    return 0;
}

void EpollBackend::Modify(int fd, std::uint32_t events, EventSource& src)
{
    epoll_event ev{};
    ev.events = events;
    ev.data.ptr = &src;
    if (::epoll_ctl(epfd_.get(), EPOLL_CTL_MOD, fd, &ev) != 0)
        LOG_FATAL("epoll_ctl(MOD) 失败 fd={} errno={}", fd, errno);
}

void EpollBackend::Unwatch(int fd, EventSource& src)
{
    src.Disarm(); // 先失效：之后本轮同一批里残留的该源事件被 Dispatch 丢弃
    if (::epoll_ctl(epfd_.get(), EPOLL_CTL_DEL, fd, nullptr) != 0)
        LOG_FATAL("epoll_ctl(DEL) 失败 fd={} errno={}", fd, errno);
}

void EpollBackend::InjectBatchForTest(const ReadyEvent* batch, std::size_t n)
{
    assert(n <= static_cast<std::size_t>(kMaxEvents));
    for (std::size_t i = 0; i < n; ++i)
    {
        events_[i] = epoll_event{};
        events_[i].events = batch[i].events;
        events_[i].data.ptr = batch[i].source;
    }
    count_ = static_cast<int>(n);
}

} // namespace breeze
