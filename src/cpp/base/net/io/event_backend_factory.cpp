#include "base/net/io/event_backend_factory.h"

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/io/epoll/epoll_backend.h"

namespace breeze
{

BackendKind DefaultBackendKind() noexcept { return BackendKind::Epoll; }

BackendKind ResolveBackendKind(BackendKind kind) noexcept
{
    return kind == BackendKind::Default ? DefaultBackendKind() : kind;
}

std::unique_ptr<IEventBackend> CreateEventBackend(BackendKind kind)
{
    switch (ResolveBackendKind(kind))
    {
        case BackendKind::Epoll:
        case BackendKind::Default: // ResolveBackendKind 之后不会出现，列出来让 switch 覆盖全部枚举
            return std::make_unique<EpollBackend>();
    }
    LOG_FATAL("未知的 BackendKind {}", static_cast<int>(kind));
    return nullptr;
}

} // namespace breeze
