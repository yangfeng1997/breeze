#include "base/net/kcp/kcp_endpoint.h"

namespace breeze
{

std::optional<KcpEndpoint> KcpEndpoint::Make(std::string_view ip, std::uint16_t port)
{
    if (auto ep = Endpoint::Udp(ip, port))
        return KcpEndpoint(std::move(*ep));
    return std::nullopt;
}

std::optional<KcpEndpoint> KcpEndpoint::Parse(std::string_view text)
{
    if (const auto ep = Endpoint::Parse(text))
        return From(*ep);
    return std::nullopt;
}

std::optional<KcpEndpoint> KcpEndpoint::From(const Endpoint& ep)
{
    if (ep.kind() != Endpoint::Kind::Udp)
        return std::nullopt;
    return KcpEndpoint(ep);
}

} // namespace breeze
