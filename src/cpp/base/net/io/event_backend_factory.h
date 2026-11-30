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
    Epoll,   // 生产默认
    Poll,    // 第二个就绪式后端：测试与诊断用，不承诺性能
};

// 进程级默认后端：生产恒为 Epoll；只有测试可以经 SetDefaultBackendKindForTest 改它。
BackendKind DefaultBackendKind() noexcept;

// 仅测试用：改进程级默认后端，让所有以默认选项创建的 EventLoop（含 EventLoopGroup 里的）都用它。
// 由测试公共件在 main 之前按环境变量 BREEZE_NET_TEST_BACKEND 调用（见 testing/test_backend_env.cpp）。
void SetDefaultBackendKindForTest(BackendKind kind) noexcept;

// 把 Default 解析成具体种类，其余原样返回。
BackendKind ResolveBackendKind(BackendKind kind) noexcept;

// 创建后端（尚未 Init）。
std::unique_ptr<IEventBackend> CreateEventBackend(BackendKind kind);

} // namespace breeze
