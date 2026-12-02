// libFuzzer：LengthPrefixCodec 的解码路径（内部链路 / Agent 的 UDS 数据通道 / 大量测试都用它）。
// 默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
//
// 第 0 字节选长度上限档位，其余是线上字节。检查 Decode 的契约：NeedMore / Error 不得消耗（used 必须是 0）也不得改动缓冲；
// Ok 的 used 必须在 [1, size] 内；整块喂入与逐字节喂入得到的帧序列、是否出错必须一致（任意切分不变）。
// 跑法：  ./length_prefix_fuzz corpus/ -max_len=2048

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "base/net/codec/length_prefix_codec.h"

using namespace breeze;

namespace
{

// byte_by_byte：每收到一个字节就把能解的帧解完；否则整块收完再解。
std::vector<std::string> DecodeAll(std::size_t max_frame, const std::vector<std::byte>& input, bool byte_by_byte, bool& error)
{
    LengthPrefixCodec codec(max_frame);
    std::vector<std::string> frames;
    std::vector<std::byte> pending; // 已收到但还没解出的字节
    error = false;
    std::size_t fed = 0;
    do
    {
        const std::size_t step = byte_by_byte ? (fed < input.size() ? 1 : 0) : input.size() - fed;
        pending.insert(pending.end(),
                       input.begin() + static_cast<std::ptrdiff_t>(fed),
                       input.begin() + static_cast<std::ptrdiff_t>(fed + step));
        fed += step;
        for (;;)
        {
            std::size_t used = 0;
            const std::vector<std::byte> before = pending;
            const DecodeResult r = codec.Decode(
                std::span<std::byte>(pending),
                [&](std::span<const std::byte> p) { frames.emplace_back(reinterpret_cast<const char*>(p.data()), p.size()); },
                used);
            if (r == DecodeResult::NeedMore || r == DecodeResult::Error)
            {
                if (used != 0 || pending != before)
                    __builtin_trap(); // NeedMore / Error 不得消耗也不得改动缓冲
                if (r == DecodeResult::Error)
                {
                    error = true;
                    return frames;
                }
                break;
            }
            if (used == 0 || used > pending.size())
                __builtin_trap();
            pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(used));
        }
    } while (fed < input.size());
    return frames;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size == 0)
        return 0;
    static constexpr std::size_t kMax[] = {8, 64, 1024, 64 * 1024};
    const std::size_t max_frame = kMax[data[0] & 3];
    std::vector<std::byte> buf(size - 1);
    if (size > 1)
        std::memcpy(buf.data(), data + 1, size - 1);
    bool e1 = false;
    bool e2 = false;
    const auto whole = DecodeAll(max_frame, buf, false, e1);
    const auto bytes = DecodeAll(max_frame, buf, true, e2);
    if (whole != bytes || e1 != e2)
        __builtin_trap(); // 切分方式不应影响结果
    return 0;
}
