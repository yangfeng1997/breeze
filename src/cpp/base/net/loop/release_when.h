// 在 loop 线程上，等某个条件成立之后再释放一个共享持有的对象，调用方不阻塞。
//
// 用在“停止一个会被 loop 上的回调引用的对象”之后：对象要等它的连接把 OnClosed 回调完才能销毁，
// 但析构它的线程不该为此等着（muduo 的 TcpServer 析构是同样的思路：把销毁交给 loop 线程）。
// 轮询而不是回调：回调要让对象持有指向自己的闭包（环），loop 先销毁时会泄漏；定时器闭包随 loop 一起销毁，不会。

#pragma once

#include <chrono>
#include <memory>
#include <utility>

#include "base/net/loop/event_loop.h"

namespace breeze
{

// 只能在 loop 线程上调用。done() 为真就立即释放 owner（离开作用域）；否则每 1ms 检查一次，最多等 timeout，
// 到点也释放（和以前析构里“最多等 5 秒”的自旋一样，超时说明有回调丢了，释放优于永远泄漏）。
// owner 在某次定时器回调里被释放；loop 在期间被销毁，定时器随之销毁、owner 一并释放。
template <class T, class Pred>
void ReleaseWhen(EventLoop& loop,
                 std::shared_ptr<T> owner,
                 Pred done,
                 std::chrono::milliseconds timeout = std::chrono::milliseconds(5000))
{
    using namespace std::chrono_literals;
    if (done() || timeout <= 0ms)
        return;
    EventLoop* lp = &loop;
    loop.RunAfter(1ms,
                  [lp, owner = std::move(owner), done = std::move(done), timeout]() mutable
                  { ReleaseWhen(*lp, std::move(owner), std::move(done), timeout - 1ms); });
}

} // namespace breeze
