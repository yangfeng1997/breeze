// libFuzzer：Agent 信封（64 字节头 + 业务载荷）的解析。载荷在共享内存里，对端随时能改，信封是不可信输入。
// 默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
//
// 检查：不崩、不越界；解析成功（kOk）的信封写回再比较：WriteEnvelopeHead 与 ParseEnvelope 互逆，头的 64 字节必须原样回来
// （保留字段必须是 0 才会通过解析，所以没有"规范化"的余地）。
// 跑法：  ./envelope_fuzz corpus/ -max_len=512

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "base/net/agent/envelope.h"

using namespace breeze::agent;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const auto bytes = std::as_bytes(std::span(data, size));
    EnvelopeHead head{};
    if (ParseEnvelope(bytes, head) != EnvStatus::kOk)
        return 0;
    std::array<std::byte, 64> out{};
    WriteEnvelopeHead(out, head);
    if (std::memcmp(out.data(), bytes.data(), out.size()) != 0)
        __builtin_trap(); // 头写出再读回不一致
    return 0;
}
