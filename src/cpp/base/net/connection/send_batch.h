// EventLoop 一次攒给同一条连接的 Send 条数上限（一帧占两个 iovec，16 条 = 32 个，远小于 IOV_MAX）。
// 单独成头文件：event_loop.h 要用它定暂存数组的大小，却不该为此 include 整个 IConnection。

#pragma once

#include <cstddef>

namespace breeze
{

inline constexpr std::size_t kMaxSendBatch = 16;

} // namespace breeze
