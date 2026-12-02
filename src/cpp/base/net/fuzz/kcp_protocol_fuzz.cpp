// libFuzzer：KCP 通道的数据报解析（Hello / Accept / Reject / Ping / Pong / Close / Data）。UDP 数据报谁都能发，
// 所以 Parse 是纯粹的不可信输入入口。默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
//
// 检查：不崩、不越界；解析成功的 Data 包，body 必须落在入参范围内（它是指回入参的视图）；解析成功的控制包重新编码再解析，类型与 conv 不变。
// 跑法：  ./kcp_protocol_fuzz corpus/ -max_len=2048

#include <cstddef>
#include <cstdint>
#include <span>

#include "base/net/kcp/kcp_protocol.h"

using namespace breeze::kcp;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const auto bytes = std::as_bytes(std::span(data, size));
    const auto p = Parse(bytes);
    if (!p)
        return 0;
    if (p->type == PacketType::Data)
    {
        const std::byte* lo = bytes.data();
        const std::byte* hi = bytes.data() + bytes.size();
        if (p->body.size() != 0 && (p->body.data() < lo || p->body.data() + p->body.size() > hi))
            __builtin_trap(); // body 跑出了入参
    }
    else
    {
        // 控制包：编码再解析应该得到同一个类型与 conv。
        Control c;
        bool have = true;
        switch (p->type)
        {
            case PacketType::Hello:
                c = EncodeHello(p->conv, p->token);
                break;
            case PacketType::Accept:
                c = EncodeAccept(p->conv);
                break;
            case PacketType::Ping:
                c = EncodePing(p->conv);
                break;
            case PacketType::Pong:
                c = EncodePong(p->conv);
                break;
            case PacketType::Close:
                c = EncodeClose(p->conv, p->reason);
                break;
            default:
                have = false; // Reject 等：没有对称的重编码入口
                break;
        }
        if (have)
        {
            const auto q = Parse(c.view());
            if (!q || q->type != p->type || q->conv != p->conv)
                __builtin_trap();
        }
    }
    return 0;
}
