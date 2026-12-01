#include "base/net/loop/group_registry.h"

#include <cerrno>

namespace breeze
{

GroupRegistry& GroupRegistry::Global()
{
    static GroupRegistry instance;
    return instance;
}

int GroupRegistry::Register(EventLoopGroup* group, std::uint32_t& id_out) noexcept
{
    for (std::uint32_t i = 0; i < kCapacity; ++i)
    {
        bool expected = false;
        if (taken_[i].compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        {
            groups_[i].store(group, std::memory_order_release);
            id_out = i;
            return 0;
        }
    }
    return ENOSPC;
}

int GroupRegistry::RegisterLoop(EventLoop* loop, std::uint32_t& id_out) noexcept
{
    for (std::uint32_t i = 0; i < kCapacity; ++i)
    {
        bool expected = false;
        if (taken_[i].compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        {
            loops_[i].store(loop, std::memory_order_release);
            id_out = i;
            return 0;
        }
    }
    return ENOSPC;
}

void GroupRegistry::Unregister(std::uint32_t id) noexcept
{
    if (id >= kCapacity)
        return;
    groups_[id].store(nullptr, std::memory_order_release);
    loops_[id].store(nullptr, std::memory_order_release);
    taken_[id].store(false, std::memory_order_release);
}

EventLoopGroup* GroupRegistry::Find(std::uint32_t id) const noexcept
{
    return id < kCapacity ? groups_[id].load(std::memory_order_acquire) : nullptr;
}

EventLoop* GroupRegistry::FindLoop(std::uint32_t id) const noexcept
{
    return id < kCapacity ? loops_[id].load(std::memory_order_acquire) : nullptr;
}

} // namespace breeze
