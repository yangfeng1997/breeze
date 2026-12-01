#include "base/net/agent/agent_server.h"
#include <cerrno>

namespace breeze::agent
{

AgentServer::AgentServer(EventLoop& loop, const Endpoint& endpoint, RouteTable& table, AgentServerOptions options)
    : router_(table, std::move(options.router))
    , server_(loop,
              endpoint,
              std::move(options.shm),
              router_,
              ShmUdsDataPath{&router_,
                             options.codec ? std::move(options.codec) : FrameCodecFactory(LengthPrefixCodecFactory(options.max_frame)),
                             options.connection})
{
}

AgentServer::~AgentServer() = default;

int AgentServer::Start() { return server_.Start(); }

} // namespace breeze::agent
