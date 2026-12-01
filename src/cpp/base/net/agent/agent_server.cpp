#include "base/net/agent/agent_server.h"
#include <cerrno>

namespace breeze::agent
{

AgentServer::AgentServer(EventLoop& loop, const Endpoint& endpoint, RouteTable& table, AgentServerOptions options)
    : default_codec_(options.max_frame)
    , codec_(options.codec != nullptr ? options.codec : &default_codec_)
    , connection_(options.connection)
    , router_(table, std::move(options.router))
    , server_(loop, endpoint, std::move(options.shm), router_, ShmUdsDataPath{&router_, codec_, connection_})
{
}

AgentServer::~AgentServer() = default;

int AgentServer::Start() { return server_.Start(); }

} // namespace breeze::agent
