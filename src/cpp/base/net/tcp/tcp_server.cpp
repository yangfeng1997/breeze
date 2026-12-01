#include "base/net/tcp/tcp_server.h"

#include <utility>

namespace breeze
{

namespace
{

StreamServerOptions ToStreamOptions(TcpServerOptions&& o)
{
    StreamServerOptions s;
    s.connection = o.connection;
    s.tcp = o.tcp;
    s.tls = std::move(o.tls);
    s.accept_filter = std::move(o.accept_filter);
    s.backlog = o.backlog;
    return s;
}

} // namespace

TcpServer::TcpServer(EventLoop& base,
                     const TcpEndpoint& endpoint,
                     TcpServerOptions options,
                     IConnectionHandler& handler,
                     FrameCodecFactory factory,
                     EventLoopGroup* workers)
    : listener_(base, endpoint.endpoint(), ToStreamOptions(std::move(options)), handler, std::move(factory), workers)
{
}

TcpEndpoint TcpServer::local_endpoint() const
{
    // listener 的端点由构造时的 TcpEndpoint 而来，绑定后只是填上实际端口，种类不会变，所以转换一定成功。
    return *TcpEndpoint::From(endpoint());
}

} // namespace breeze
