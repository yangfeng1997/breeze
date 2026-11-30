// 仅测试用：手工构造的一条“就绪事件”。后端的 InjectBatchForTest 用一批它替换 Wait 收集到的结果，
// 让测试不依赖内核返回事件的顺序；之后调 Dispatch 即按给定顺序分发。

#pragma once

#include <cstdint>

#include "base/net/io/event_source.h"

namespace breeze
{

struct ReadyEvent
{
    EventSource* source;
    std::uint32_t events;
};

} // namespace breeze
