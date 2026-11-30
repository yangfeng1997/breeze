// 就绪式后端（epoll / poll / 将来的 kqueue）的 fd 注册接口。完成式后端（io_uring / IOCP）不实现它。
//
// 事件位词汇统一用 <poll.h> 的 POLLIN / POLLOUT / POLLERR / POLLHUP / POLLRDHUP。Linux 上它们与 EPOLL* 同值，
// EpollBackend 用 static_assert 钉住并原样透传；驱动与连接只写 POLL*，EPOLL* 只出现在 io/epoll/。保持水平触发。
//
// 生命周期规则（审计结论见实施记录）：
// - 事件源（EventSource）归拥有者，注销前不能销毁；Unwatch 之后对象仍可留到本轮 Dispatch 结束再销毁。
// - 同一个 fd 换拥有者、或交接给新的事件源，必须先 Unwatch 再 Watch。
// - 回调里可以 Unwatch 任何事件源（包括自己），也可以销毁自己（Dispatch 回调返回后不再访问它）；
//   但不能销毁同一批里还没分发的别的事件源——那些要延后到 Dispatch 结束之后（任务阶段 / 回收阶段）。

#pragma once

#include <poll.h>

#include <cstdint>

#include "base/net/io/event_source.h"

namespace breeze
{

class IFdWatcher
{
public:
    virtual ~IFdWatcher() = default;

    // 登记 fd 关注的事件。返回 errno：新 fd 登记失败是可恢复的资源耗尽（ENOSPC / ENOMEM），调用方只关这一条连接。
    // 成功后 src 才生效（armed）。
    [[nodiscard]] virtual int Watch(int fd, std::uint32_t events, EventSource& src) = 0;

    // 修改已登记 fd 的关注事件，src 保持不变。已登记的 fd 改不动是不可恢复的，LOG_FATAL。
    virtual void Modify(int fd, std::uint32_t events, EventSource& src) = 0;

    // 注销：先让 src 失效，再删内核里的登记；之后本轮同一批里残留的该源事件不再分发。失败同样 LOG_FATAL。
    virtual void Unwatch(int fd, EventSource& src) = 0;
};

} // namespace breeze
