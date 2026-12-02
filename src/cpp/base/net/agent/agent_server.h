// Agent 一侧的整套服务端：监听一个 UDS，App 经共享内存或仅 UDS 接入（握手时协商，见 shm_channel_server.h），
// 消息交给 AgentRouter 解析信封、核对身份、判过期、查路由表、转发（见 agent_router.h）。
// 实现 IServer：NetModule 经它持有，随模块启停。设计见 docs/共享内存IPC设计.md §6.1 / §10。
//
// **只用一个 EventLoop**：路由器与路由表是单线程访问的，通道、握手、仅 UDS 的连接、
// 以及 Agent 之间的链路（用 router() 当 IConnectionHandler）的回调都必须在这个 loop 的线程上——链路的 TcpServer / TcpClient
// 也要接在同一个 loop 上、不带 workers。
// Agent 之间的链路用 router() 当处理器接进来（NetModule::AddIoServer / AddIoClient），再把"远端 Node 经哪条链路"登记进路由表。
//
// **不能在自己那个 loop 的线程里销毁**（回调里 reset、或 Post 到 loop 上去 reset）：路由器是本对象的成员、又是通道的处理器，
// 而 ShmChannelServer 在 loop 线程里析构会推迟销毁（之后还要把 OnClosed 回调给处理器），路由器却随本对象立刻销毁了。
// 析构里检查到就直接 LOG_FATAL，不是静默地留一个悬空的处理器；要在别的线程销毁（NetModule 就是这样持有它的）。

#pragma once

#include <cstddef>

#include "base/net/agent/agent_router.h"
#include "base/net/agent/route_table.h"
#include "base/net/codec/frame_codec_interface.h"
#include "base/net/codec/length_prefix_codec.h"
#include "base/net/connection/connection_options.h"
#include "base/net/connection/server_interface.h"
#include "base/net/endpoint/endpoint.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/agent/shm/shm_channel_server.h"

namespace breeze::agent
{

struct AgentServerOptions
{
    ShmServerOptions shm;       // 共享内存通道的配额、保留、超时（allow_shm 在里面）
    ConnectionOptions connection; // 仅 UDS 的对端的连接选项
    // 仅 UDS 的数据通道的帧格式：不给（空）就用 LengthPrefixCodec，payload 上限 max_frame。App 那边（AgentClientOptions::codec）要一致。
    FrameCodecFactory codec;
    std::size_t max_frame = 1 << 20;
    AgentRouterOptions router;
};

class AgentServer final : public IServer
{
public:
    // table 只持引用，要比本对象活得久；只在路由器所在的 loop 线程上访问。
    AgentServer(EventLoop& loop, const Endpoint& endpoint, RouteTable& table, AgentServerOptions options = {});
    ~AgentServer() override;

    // 0 = 成功；其余见 ShmChannelServer::Start。
    [[nodiscard]] int Start() override;
    void Stop() override { server_.Stop(); }
    const Endpoint& endpoint() const noexcept override { return server_.endpoint(); }

    AgentRouter& router() noexcept { return router_; }
    ShmServerStats shm_stats() const noexcept { return server_.stats(); }

private:
    EventLoop& loop_;
    AgentRouter router_;
    ShmChannelServer server_;
};

} // namespace breeze::agent
