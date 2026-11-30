// 事件源：fd 就绪时被回调的接收者。由拥有者（连接、Acceptor、Connector、UdpSocket……）内嵌，生命周期归拥有者；
// IFdWatcher 只保存它的指针，不拥有、不计数。注册 / 注销规则见 fd_watcher_interface.h。
//
// 为什么不是虚接口：连接对象的 vptr 已经被 IConnection 占着，再继承一个事件接口就是第二个 vptr 或把事件回调
// 暴露在公开接口里；内嵌一个函数指针加 self，叶子类还能直接绑定到非虚的 OnEvents，热路径少一次虚调用。
//
// 16 字节：回调 + (拥有者指针 | armed 位)。armed 编码在指针最低位（拥有者对象至少 2 字节对齐），
// 是为了让 StreamConnection 的热区仍然落在 128 字节里（多 8 字节就会让空队列检查 out_ 掉到第三条缓存行）。

#pragma once

#include <cstdint>

namespace breeze
{

class EventSource
{
public:
    using Callback = void (*)(void* owner, std::uint32_t events);

    EventSource() noexcept = default;

    // 把拥有者 owner 的成员函数 Fn 绑定成回调（未 armed）。Fn 是非虚的 final 类成员时，调用在 thunk 里直接内联。
    template <class T, void (T::*Fn)(std::uint32_t)>
    static EventSource Of(T* owner) noexcept
    {
        static_assert(alignof(T) >= 2, "armed 位占用拥有者指针的最低位");
        EventSource s;
        s.on_events_ = [](void* p, std::uint32_t events) { (static_cast<T*>(p)->*Fn)(events); };
        s.owner_bits_ = reinterpret_cast<std::uintptr_t>(owner);
        return s;
    }

    // ---- 只给 IFdWatcher 的实现用 ----
    // Watch 成功后 Arm，Unwatch 先 Disarm。分发每个事件前检查 armed()：同一批里先到的回调注销了后到的源，
    // 那条旧事件会被丢弃（不进回调，也不依赖拥有者自己的状态守卫）。回调返回后不得再访问本对象（拥有者可能销毁了自己）。
    bool armed() const noexcept { return (owner_bits_ & 1u) != 0; }
    void Arm() noexcept { owner_bits_ |= 1u; }
    void Disarm() noexcept { owner_bits_ &= ~std::uintptr_t{1}; }
    void Invoke(std::uint32_t events) const { on_events_(reinterpret_cast<void*>(owner_bits_ & ~std::uintptr_t{1}), events); }

private:
    Callback on_events_ = nullptr;
    std::uintptr_t owner_bits_ = 0;
};

static_assert(sizeof(EventSource) == 2 * sizeof(void*));

} // namespace breeze
