#include "base/net/loop/poller.h"

#include <atomic>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/poller/epoll_poller.h"
#include "base/net/loop/poller/poll_poller.h"

namespace breeze
{

namespace
{
// 常量初始化：测试公共件在 main 之前的静态初始化里就可能调用 SetDefaultKindForTest，不受初始化顺序影响。
std::atomic<Poller::Kind> g_default_kind{Poller::Kind::Epoll};
} // namespace

Poller::Kind Poller::DefaultKind() noexcept { return g_default_kind.load(std::memory_order_relaxed); }

void Poller::SetDefaultKindForTest(Kind kind) noexcept
{
    g_default_kind.store(kind == Kind::Default ? Kind::Epoll : kind, std::memory_order_relaxed);
}

std::unique_ptr<Poller> Poller::Create(Kind kind)
{
    switch (kind == Kind::Default ? DefaultKind() : kind)
    {
        case Kind::Poll:
            return std::make_unique<PollPoller>();
        case Kind::Epoll:
        case Kind::Default: // 上面已解析，不会出现；列出来让 switch 覆盖全部枚举
            return std::make_unique<EpollPoller>();
    }
    LOG_FATAL("未知的 Poller::Kind {}", static_cast<int>(kind));
    return nullptr;
}

} // namespace breeze
