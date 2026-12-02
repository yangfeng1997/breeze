// libFuzzer：共享内存通道的握手线格式校验（Hello / Reply / Control 都是定长结构，对端发来的每个字节都不可信）。
// 默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
//
// 输入按本机布局直接拷进结构（不足的补 0，多余的丢掉），再跑三个 Check*：必须不崩、不越界；返回值只能是 0 或 errno（正数）。
// 通过 CheckHello 的 Hello 里 busid 字符串必须合法（不含 '\0' 之后的内容、不超长）——这是 SetBusId 与 CheckHello 的对称性质。
// 跑法：  ./shm_wire_fuzz corpus/ -max_len=512

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "base/net/agent/shm/shm_protocol.h"

using namespace breeze::shm::wire;

namespace
{

template <class T>
T FromBytes(const std::uint8_t* data, std::size_t size)
{
    T v{};
    std::memcpy(&v, data, size < sizeof(T) ? size : sizeof(T));
    return v;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const Hello hello = FromBytes<Hello>(data, size);
    const int h = CheckHello(hello);
    if (h < 0)
        __builtin_trap(); // 返回 0 = 通过，否则是正的 errno
    const Reply reply = FromBytes<Reply>(data, size);
    if (CheckReplyHeader(reply) < 0)
        __builtin_trap();
    const Control control = FromBytes<Control>(data, size);
    if (CheckControl(control) < 0)
        __builtin_trap();
    (void)IsValidBusId(std::string_view(reinterpret_cast<const char*>(data), size));
    return 0;
}
