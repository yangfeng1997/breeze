#include "base/net/agent/agent_server.h"
#include <cerrno>

#include "base/logger/logger.h"
#include "base/logger/logger_macros.h"
#include "base/net/loop/event_loop.h"

namespace breeze::agent
{

AgentServer::AgentServer(EventLoop& loop, const Endpoint& endpoint, RouteTable& table, AgentServerOptions options)
    : loop_(loop)
    , router_(table, std::move(options.router))
    , server_(loop,
              endpoint,
              std::move(options.shm),
              router_,
              ShmUdsDataPath{&router_,
                             options.codec ? std::move(options.codec) : FrameCodecFactory(LengthPrefixCodecFactory(options.max_frame)),
                             options.connection})
{
}

AgentServer::~AgentServer()
{
    // 见头文件：成员 server_ 在 loop 线程里析构会推迟销毁，之后还要回调 router_，而 router_ 随本对象立刻没了。
    if (loop_.RunningInThisThread())
        LOG_FATAL("AgentServer 不能在自己 loop 的线程里销毁（它自带 AgentRouter 当处理器，推迟销毁会回调到已销毁的路由器）；请在别的线程销毁");
}

int AgentServer::Start() { return server_.Start(); }

} // namespace breeze::agent
