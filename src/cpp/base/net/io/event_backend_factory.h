// 后端装配：按 BackendKind 创建 IEventBackend。EventLoop 经它拿到后端，除工厂本身外没有任何代码认识具体后端类型。
// BackendKind 是内部装配项，不是业务配置；生产路径不读环境变量。

#pragma once

#include <cstdint>
#include <memory>

#include "base/net/io/event_backend_interface.h"

namespace breeze
{

enum class BackendKind : std::uint8_t
{
    Default, // 取 DefaultBackendKind()
    Epoll,
};

// 进程级默认后端：生产恒为 Epoll。
BackendKind DefaultBackendKind() noexcept;

// 把 Default 解析成具体种类，其余原样返回。
BackendKind ResolveBackendKind(BackendKind kind) noexcept;

// 创建后端（尚未 Init）。
std::unique_ptr<IEventBackend> CreateEventBackend(BackendKind kind);

} // namespace breeze
