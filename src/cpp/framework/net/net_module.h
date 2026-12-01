// 网络模块：装配 IO 线程（一个 base loop，加可选的 worker 线程组）、各传输的服务端 / 客户端（经 INetServer / INetClient
// 接口持有）与 MainLoopExecutor，把连接事件回投 App 主循环。
// IO 线程是 muduo 式的：NetModule 持有一个 base loop（自己的一个线程，负责 accept、客户端连接、Agent、rudp 客户端），
// io_threads 是另外的 worker 线程数——0 = 所有 IO 都在 base 上；N > 0 = 服务端接受的新连接分发到 N 个 worker。
// 设计见 docs/网络库设计.md §5。这里只做装配，不含 IO 逻辑。
//
// 用法：业务模块 DependsOn("net")，在 Init 里 AddServer / AddClient（传 IMainLoopHandler 与 IFrameCodecFactory）；
// NetModule::Start 起 workers，再依次起 server 与 client，最后起 base 线程。IO 线程把事件入队后 App::Notify()，
// 主循环调 Wake()，Wake = Drain(budget)。
//
// 两种构造：
//   NetModule(app)           Init 时从 ConfigModule 读 `net` 段（config/schema/net.proto），DependsOn("config")
//   NetModule(app, options)  直接给选项（测试，或不走配置的进程），不依赖 config
//
// App 在主循环退出后调用 Stop：base 与 workers 优雅关闭，再把事件 Drain 到空（含每条连接的 OnClosed）。
// 业务 Stop 后仍须保留回调所需资源，到 Shutdown 才释放。直接销毁只做兜底：停 IO、丢弃未消费事件。
// 见 TestShutdownDrainsEveryClosed。
// 日志部署建议：网络库所在进程把日志 Overflow 配成 DropOldest——默认 Block，磁盘变慢会卡住 IO 线程。

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/net/agent/agent_client.h"
#include "base/net/agent/agent_server.h"
#include "base/net/connection/connection_options.h"
#include "base/net/connection/net_client_interface.h"
#include "base/net/connection/net_server_interface.h"
#include "base/net/loop/event_loop.h"
#include "base/net/loop/event_loop_group.h"
#include "base/net/loop/net_stats.h"
#include "base/net/rudp/rudp_client.h"
#include "base/net/rudp/rudp_options.h"
#include "base/net/rudp/rudp_server.h"
#include "base/net/stream/stream_client.h"
#include "base/net/stream/stream_server.h"
#include "base/net/tcp/tcp_client.h"
#include "base/net/tcp/tcp_options.h"
#include "base/net/tcp/tcp_server.h"
#include "base/net/uds/uds_client.h"
#include "base/net/uds/uds_server.h"
#include "base/net/ws/ws_options.h"
#include "base/thread/thread.h"
#include "framework/app/module.h"
#include "framework/net/main_loop_executor.h"
#include "framework/net/main_loop_handler_interface.h"
#include "framework/net/net_module_tls.h"
#include "gen/config/net_config.h"

namespace breeze
{

// 本机 Agent（Sidecar）：App 一侧 AddAgentClient 用（配置里的 net.agent_*）。
struct AgentLinkOptions
{
    std::string endpoint = "unix:///run/breeze/agent.sock";
    // 是否启用共享内存。true：握手时要共享内存，Agent 不提供或给不了时自动退化成仅 UDS；false：只用 UDS。
    bool shm_enabled = true;
    // 共享内存每条环的容量（字节，2 的幂）；0 = 默认。
    std::uint64_t ring_capacity = 0;
};

struct NetModuleOptions
{
    // worker 线程数（muduo 的 setThreadNum）：0 = 所有 IO 都在 base 上（一个 IO 线程）；N > 0 = 服务端接受的新连接分发到 N 个 worker，
    // base 只做 accept、客户端连接、Agent、rudp 客户端。0 到 256。
    std::uint32_t io_threads = 0;
    // 连接数上限：base 与每个 worker 的连接表都按它预分配（每槽 64 字节）。1 到 2^20。
    std::uint32_t max_connections_per_loop = 65536;
    ConnectionOptions connection; // AddServer / AddClient 不另给选项时用它
    TcpOptions tcp;               // 同上，只对 TCP 端点生效
    RUdpOptions rudp; // 同上，只对 udp:// 端点（rudp）生效；net.proto 里还没有 rudp 段，配置驱动的构造用代码里的默认值
    InboundLimits inbound;
    AgentLinkOptions agent;
    std::size_t wake_budget = 1024;
    std::chrono::milliseconds shutdown_deadline{5000};

    // ---- tls:// / wss:// ----
    // 证书路径来自 net.tls（也可在代码里直接给）。Init 时按它建一次上下文：cert_chain_file 非空建服务端上下文，
    // server_name 非空建客户端上下文；建失败 Init 就失败。端点用了 TLS 却没有对应上下文，AddServer / AddClient 就报错。
    TlsCredentialsOptions tls;
    // ---- ws:// / wss:// ----
    // 帧选项；端点的路径（"ws://host:port/game" 里的 /game）覆盖 ws_server.path / ws_client.path。
    WsServerOptions ws_server;
    WsClientOptions ws_client;
    // 不另给 RUdpServerOptions 时使用；SO_REUSEPORT 按全部 worker 分流（没有 worker 时只有 base 一个 socket）。
    bool rudp_reuse_port = false;
};

// 校验 net.proto 的取值范围由配置库负责；这里只做字段搬运与单位换算。
NetModuleOptions NetModuleOptionsFrom(const config::NetConfig& cfg);

class NetModule final : public Module, public IWaker
{
public:
    explicit NetModule(App& app);
    NetModule(App& app, NetModuleOptions options);
    ~NetModule() override;

    std::string_view Name() const override { return "net"; }
    std::vector<std::string_view> DependsOn() const override;
    std::expected<void, Error> Init() override;
    std::expected<void, Error> Start() override;

    // = executor.Drain(wake_budget)：true 表示仍有积压，App 会补一个唤醒再转一轮。
    bool Wake() override;

    // 装配：Init 之后、Start 之前（通常在依赖 net 的模块的 Init 里）。endpoint 是 tcp://ip:port | tls://ip:port |
    // ws://ip:port[/path] | wss://ip:port[/path] | unix:///path | unix-abstract://name |
    // udp://ip:port（配置里直接写字符串）； 不合法返回错误并带上原字符串。**ws:// / wss:// 自带分帧**，用不带 codec
    // 工厂的重载；给它工厂是错误（不静默忽略）。 返回的指针在模块存活期内有效。 之后经 INetClient::Send /
    // ConnectionHandle 发送；handler 与 factory 要比 Shutdown 活得久。 udp:// 的 AddServer 装配的是 rudp
    // 服务端（用模块的 rudp 与 rudp_reuse_port；显式选项里只有 connection 与 accept_filter 对它有意义），factory
    // 对它被忽略：rudp 的消息自带边界，没有 codec。要签发票据就要拿到 RUdpServer， 用 AddRUdpServer（或对返回的
    // INetServer* 做 dynamic_cast）。 AddClient 不收 udp://：rudp 客户端要凭票据握手，用 AddRUdpClient。 不带 codec
    // 工厂：只收 ws:// / wss://（WebSocket 自带分帧，选项取 NetModuleOptions::ws_server）。
    std::expected<INetServer*, Error> AddServer(std::string_view endpoint, IMainLoopHandler& handler);
    std::expected<INetServer*, Error> AddServer(std::string_view endpoint,
                                                IMainLoopHandler& handler,
                                                StreamServerOptions options);
    std::expected<INetServer*, Error> AddServer(std::string_view endpoint,
                                                IMainLoopHandler& handler,
                                                const IFrameCodecFactory& factory);
    std::expected<INetServer*, Error> AddServer(std::string_view endpoint,
                                                IMainLoopHandler& handler,
                                                const IFrameCodecFactory& factory,
                                                StreamServerOptions options);
    // 不带 codec 工厂：只收 ws:// / wss://（选项取 NetModuleOptions::ws_client；Host 头默认用端点里的 authority）。
    std::expected<INetClient*, Error> AddClient(std::string_view endpoint,
                                                IMainLoopHandler& handler,
                                                ReconnectPolicy policy = {});
    std::expected<INetClient*, Error> AddClient(std::string_view endpoint,
                                                IMainLoopHandler& handler,
                                                StreamClientOptions options,
                                                ReconnectPolicy policy = {});
    std::expected<INetClient*, Error> AddClient(std::string_view endpoint,
                                                IMainLoopHandler& handler,
                                                const IFrameCodecFactory& factory);
    std::expected<INetClient*, Error> AddClient(std::string_view endpoint,
                                                IMainLoopHandler& handler,
                                                const IFrameCodecFactory& factory,
                                                StreamClientOptions options,
                                                ReconnectPolicy policy);

    // ---- 本机 Agent（Sidecar）：设计见 docs/共享内存IPC设计.md ----
    // App 一侧：连本机 Agent，握手时协商用共享内存（+ UDS 探活）还是仅 UDS（见
    // agent/agent_client.h），连上之后表现成一条普通连接， 业务回调照常经 IMainLoopHandler 在主循环线程上执行、经
    // ConnectionHandle 发送，共享内存与否对业务透明。随模块启动，断线自动重连 / Reattach。
    // 第一个重载：端点、是否启用共享内存（net.agent_shm_enabled，关了就是仅 UDS）、环容量取
    // NetModuleOptions::agent（net.agent_*）； busid 是这个 App 在 Agent 上的通道名；factory 是仅
    // UDS（含退化）时数据通道的帧格式，要与 Agent 那边一致，要比 Shutdown 活得久。
    // 第二个重载：全部自己给（options.codec 是帧格式）。端点必须是 UDS。
    std::expected<agent::AgentClient*, Error> AddAgentClient(std::string_view busid,
                                                             IMainLoopHandler& handler,
                                                             const IFrameCodecFactory& factory);
    std::expected<agent::AgentClient*, Error> AddAgentClient(std::string_view endpoint,
                                                             IMainLoopHandler& handler,
                                                             agent::AgentClientOptions options);
    // Agent 一侧：监听 UDS，App 经共享内存或仅 UDS 接入，消息由路由器在 IO 线程内转发（**不经主循环**，见
    // agent/agent_router.h）。
    // 路由器与路由表是单线程访问的，所以 Agent 服务端、客户端与 Agent 之间的链路（AddIoServer / AddIoClient）都只在 base 上，
    // 与 net.io_threads 无关。table 要比模块活得久，只在 base 线程上访问。第一个重载的连接选项取 NetModuleOptions::connection。
    // 返回的 AgentServer 里有路由器（router()）与统计。
    std::expected<agent::AgentServer*, Error> AddAgentServer(std::string_view endpoint, agent::RouteTable& table);
    std::expected<agent::AgentServer*, Error> AddAgentServer(std::string_view endpoint,
                                                             agent::RouteTable& table,
                                                             agent::AgentServerOptions options);
    // 回调直接在 IO 线程上执行（不回投主循环）的服务端 / 客户端：Agent 之间的转发链路用，handler 是
    // AgentServer::router()，所以连接只在 base 上（不分发到 worker）。端点是 tcp:// 或 unix://（不收 udp://）。
    // handler 与 factory 要比 Shutdown 活得久。
    std::expected<INetServer*, Error> AddIoServer(std::string_view endpoint,
                                                  IConnectionHandler& handler,
                                                  const IFrameCodecFactory& factory);
    std::expected<INetClient*, Error> AddIoClient(std::string_view endpoint,
                                                  IConnectionHandler& handler,
                                                  const IFrameCodecFactory& factory,
                                                  ReconnectPolicy policy = {});

    // rudp（可靠 UDP，KCP 之上）：设计与准入模型见 rudp/rudp_server.h、rudp_client.h。
    // 服务端随模块启动；没给选项时用 NetModuleOptions 的 connection 与 rudp。rudp 选项不合法返回错误。
    std::expected<RUdpServer*, Error> AddRUdpServer(const RUdpEndpoint& endpoint, IMainLoopHandler& handler);
    std::expected<RUdpServer*, Error> AddRUdpServer(const RUdpEndpoint& endpoint,
                                                    IMainLoopHandler& handler,
                                                    RUdpServerOptions options);
    // 客户端**不随模块启动**：票据要等控制面发下来，业务拿到后（构造时给，或 SetTicket）自己调 Start()，
    // 每次断线都要新票据（不自动重连）。随模块一起停。没给选项时用 NetModuleOptions 的 connection 与 rudp。
    std::expected<RUdpClient*, Error> AddRUdpClient(const RUdpEndpoint& server, IMainLoopHandler& handler);
    std::expected<RUdpClient*, Error> AddRUdpClient(const RUdpEndpoint& server,
                                                    IMainLoopHandler& handler,
                                                    RUdpClientOptions options);

    // 证书热更：按 NetModuleOptions::tls 里的文件路径重新读证书 / 私钥 / CA，重建 TLS 上下文并原子替换。
    // **之后新建的连接用新证书，已经建立的连接不受影响**（它们各自持有旧上下文，直到关闭）。
    // 服务端上下文与客户端上下文各自独立重载：哪个失败哪个保持旧的、错误里写明，另一个照常换。
    // 失败常见原因：文件读不出来、证书与私钥对不上（证书与私钥文件不是原子地一起换，换到一半会撞上这个——稍后重试即可）。
    // **Init 之后任意线程可调**（含 Run 之外的线程，例如收到 SIGHUP 的线程；不读也不写模块的阶段状态）。
    // 没有任何 TLS 上下文（net.tls 没配证书与 server_name），或这个构建没有 TLS，都返回错误。
    // 不做文件监听：什么时候重载由部署决定（信号、定时器、证书签发流程）。
    std::expected<void, Error> ReloadTls();

    // 在主循环线程上关闭并排空；Stop 完成后业务 Shutdown 才能安全释放 handler / factory。
    void Stop() override;
    // 保留直接调用的兼容性；没 Start 成功及重复调用都是空操作。
    void Shutdown() override;

    const NetModuleOptions& options() const noexcept { return options_; }
    // base loop（NetModule 自己的一个 IO 线程）；Init 之后可用。
    EventLoop& loop() { return base_; }
    // worker 线程组；io_threads 为 0 时没有。
    EventLoopGroup* workers() { return workers_.get(); }
    // 已经 Start 且还没开始停机。任意线程可读。
    bool running() const noexcept { return started_.load(std::memory_order_acquire) && base_.accepting(); }
    // base 与全部 worker 的计数累加（并发时各计数不是同一时刻的一致快照）。Init 之后任意线程可调。
    NetStats GetStats();
    MainLoopExecutor& executor() { return executor_; }

private:
    enum class Phase : std::uint8_t
    {
        New,
        Inited,
        Started,
        ShutDown,
    };

    std::expected<void, Error> CheckPhase(std::string_view what) const;
    void Rollback();
    // 装配 TCP / UDS 的服务端 / 客户端（handler 已经按需包装过）。AddServer / AddIoServer 与 AddClient / AddIoClient
    // 共用。
    // io_only：连接只留在 base 上、不分发到 worker（Agent 之间的链路，handler 是单线程的路由器）。
    INetServer* MakeStreamServer(const std::optional<TcpEndpoint>& tcp,
                                 const std::optional<UdsEndpoint>& uds,
                                 IConnectionHandler& handler,
                                 const IFrameCodecFactory& factory,
                                 StreamServerOptions options,
                                 bool base_only = false);
    INetClient* MakeStreamClient(const std::optional<TcpEndpoint>& tcp,
                                 const std::optional<UdsEndpoint>& uds,
                                 IConnectionHandler& handler,
                                 const IFrameCodecFactory& factory,
                                 StreamClientOptions options,
                                 ReconnectPolicy policy);

    const bool from_config_;
    NetModuleOptions options_;
    Phase phase_ = Phase::New;

    // 销毁顺序（与声明相反）：server / client → workers → base → executor。server / client 的析构在 loop
    // 仍运行时会同步停掉自己；~NetModule 先停线程。
    MainLoopExecutor executor_;
    EventLoop base_; // driven_by_caller：在 base_thread_ 里 Run；Init 时 Init
    std::unique_ptr<EventLoopGroup> workers_;
    Thread base_thread_;
    std::atomic<bool> started_{false};
    std::atomic<bool> base_done_{false}; // base_.Run() 已返回
    std::vector<std::unique_ptr<INetServer>> servers_;
    std::vector<std::unique_ptr<INetClient>> clients_;
    std::vector<std::unique_ptr<RUdpClient>> rudp_clients_; // 不随模块启动，见 AddRUdpClient
    // ws:// / wss:// 的 codec 工厂（每加一条端点建一个，与 server / client 活得一样久）。
    std::vector<std::unique_ptr<IFrameCodecFactory>> codec_factories_;
    // tls:// / wss:// 用的上下文，Init 时按 NetModuleOptions::tls 建；之后指针本身不再变（ReloadTls
    // 只换里面的上下文）。
    std::shared_ptr<ReloadableTlsLayer> tls_server_;
    std::shared_ptr<ReloadableTlsLayer> tls_client_;
};

} // namespace breeze
