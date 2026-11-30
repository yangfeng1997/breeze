// 明文字节流连接：fd 直接读写。读 / 写 / 分帧的热路径原样来自拆分之前的 StreamConnection，函数体没有改动。
// 设计见 docs/网络库设计.md §4.4 / §4.6 / §4.7。
//
// 实现与基类同在 stream_connection.cpp（不是 plain_stream_connection.cpp）：热函数调用的共用小函数
// （DecodeAll / SetWriteInterest / ShutdownWrite …）要和它们在同一个编译单元里，才能保持拆分之前的内联。

#pragma once

#include "base/net/stream/internal/stream_connection.h"

namespace breeze
{

class PlainStreamConnection final : public StreamConnection
{
public:
    SendResult Send(SharedBuffer payload) override;
    SendResult Send(std::span<const std::byte> payload) override;

private:
    friend class StreamConnection; // Create 里 new
    friend class StreamDriver;     // Dispatch 调 HandleRead / HandleWrite 与基类的 Closed / OnHangup / OnSocketError

    PlainStreamConnection(EventLoop& loop,
                          UniqueFd fd,
                          PeerInfo peer,
                          IConnectionHandler& handler,
                          std::unique_ptr<IFrameCodec> codec,
                          const ConnectionOptions& options,
                          ConnectionTable::Slot& slot,
                          std::uint32_t slot_index,
                          ConnectionHandle handle);

    // fd 事件入口：非虚，由构造函数绑定进 event_source_（final 类，thunk 里直接调用，比原来的虚调用少一次间接）。
    void OnEvents(std::uint32_t events);
    void SendFromTask(SharedBuffer payload) override;
    void SendBatchFromTask(std::span<SharedBuffer> payloads) override;
    // ICodecHost::SendRaw 的实现（握手应答、控制帧）：冷路径，单独成函数，不碰 SendImpl 的函数体。
    void WriteRaw(std::span<const std::byte> bytes) override;
    // counted：发送方（跨线程的 ConnectionHandle::Send）已经把 payload.size() 计入 pending_bytes，并做过水位检查。
    SendResult SendImpl(std::span<const std::byte> payload, SharedBuffer* owned, bool counted);
    void HandleRead();
    void HandleWrite();
};

} // namespace breeze
