// libFuzzer：Endpoint 的文本解析（配置、控制面下发的端点字符串都经它）。
// 默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
//
// 检查：不崩；解析成功的端点，ToString 再 Parse 必须得到相等的端点（Parse 与 ToString 互逆）。
// 跑法：  ./endpoint_fuzz corpus/ -max_len=300

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "base/net/endpoint/endpoint.h"

using namespace breeze;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    const auto ep = Endpoint::Parse(text);
    if (!ep)
        return 0;
    const std::string s = ep->ToString();
    const auto again = Endpoint::Parse(s);
    if (!again || !(*again == *ep))
        __builtin_trap();
    return 0;
}
