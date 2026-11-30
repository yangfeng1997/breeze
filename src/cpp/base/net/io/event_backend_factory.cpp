#include "base/net/io/event_backend_factory.h"

#include <atomic>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/io/epoll/epoll_backend.h"
#include "base/net/io/poll/poll_backend.h"

namespace breeze
{

namespace
{
// 常量初始化：测试公共件在 main 之前的静态初始化里就可能调用 SetDefaultBackendKindForTest，不受初始化顺序影响。
std::atomic<BackendKind> g_default_kind{BackendKind::Epoll};
} // namespace

BackendKind DefaultBackendKind() noexcept { return g_default_kind.load(std::memory_order_relaxed); }

void SetDefaultBackendKindForTest(BackendKind kind) noexcept
{
    g_default_kind.store(kind == BackendKind::Default ? BackendKind::Epoll : kind, std::memory_order_relaxed);
}

BackendKind ResolveBackendKind(BackendKind kind) noexcept
{
    return kind == BackendKind::Default ? DefaultBackendKind() : kind;
}

std::unique_ptr<IEventBackend> CreateEventBackend(BackendKind kind)
{
    switch (ResolveBackendKind(kind))
    {
        case BackendKind::Poll:
            return std::make_unique<PollBackend>();
        case BackendKind::Epoll:
        case BackendKind::Default: // ResolveBackendKind 之后不会出现，列出来让 switch 覆盖全部枚举
            return std::make_unique<EpollBackend>();
    }
    LOG_FATAL("未知的 BackendKind {}", static_cast<int>(kind));
    return nullptr;
}

} // namespace breeze
