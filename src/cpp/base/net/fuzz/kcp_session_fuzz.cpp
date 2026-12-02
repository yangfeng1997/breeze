// libFuzzer：KCP 会话（ikcp 的薄封装）。kcp_protocol_fuzz 只覆盖数据报的解析层，这里覆盖解析之后的状态机：
// 对端发来的段会改窗口、确认、重传、分片重组，KcpSession::Input 的输入完全不可信。
// 默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
//
// 输入是一串操作，每个操作 1 字节操作码 + 参数：
//   0  Input：下一个字节是长度 n（0..255），后面 n 字节当一个段喂进去；操作码高位置位时先把段头前 4 字节改成会话的 conv，
//      不然几乎所有输入都死在"conv 不符"那一关，走不进状态机里面。
//   1  Update：下一个字节是时间前进的毫秒数
//   2  Send：下一个字节是消息长度的 1/8，发一条消息（内容是固定字节）
//   3  Recv：把能取的消息全部取走
//   4  Flush
// 检查：Input 只能返回 0 或负数；PeekSize ≥ -1；PeekSize 非负时 Recv 必须正好返回这个长度；Send 返回 0 时 fragments ≥ 1；
// 每个操作之后 PlanUpdate 与 NeedsUpdate 必须一致（见 CheckConsistent）。
// 其余（含链路判死）都是合法结局，会话不能崩、越界、挂死。输出（要发给对端的段）直接丢掉。
// ikcp 在 fuzz 构建里是带插桩的那一份（见 CMakeLists.txt）：覆盖率反馈与 asan 进得到它里面。
// 跑法：  ./kcp_session_fuzz corpus/ -max_len=4096

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include "base/net/kcp/internal/kcp_session.h"
#include "base/net/kcp/kcp_options.h"

using namespace breeze;

namespace
{

constexpr std::uint32_t kConv = 0x11223344;

void Discard(void*, std::span<const std::byte>) {}

// 封装层自己的不变量（它直接读 ikcp 的内部结构：PlanUpdate 遍历 snd_buf、读 rmt_wnd / ts_probe 等）：
// Quiescent 当且仅当 !NeedsUpdate()（头文件写明）；排队的段数不会超过"排队 + 在途"的总数。
void CheckConsistent(const KcpSession& s, std::uint32_t now)
{
    if ((s.PlanUpdate(now).kind == UpdatePlan::Kind::Quiescent) == s.NeedsUpdate())
        __builtin_trap();
    if (s.QueuedSegments() > s.WaitSnd())
        __builtin_trap();
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    KcpOptions options; // 默认值就是合法的
    auto session = KcpSession::Create(kConv, options, &Discard, nullptr);
    if (session == nullptr)
        return 0;

    std::uint32_t now = 1000;
    session->Update(now);
    std::size_t i = 0;
    std::vector<std::byte> seg;
    std::vector<std::byte> msg;
    while (i < size)
    {
        const std::uint8_t op = data[i++];
        switch (op & 0x7F)
        {
            case 0:
            {
                if (i >= size)
                    break;
                const std::size_t want = data[i++]; // 先读长度：两个实参里一个改 i、一个读 i，求值顺序未指定
                const std::size_t n = std::min<std::size_t>(want, size - i);
                seg.assign(reinterpret_cast<const std::byte*>(data + i), reinterpret_cast<const std::byte*>(data + i + n));
                i += n;
                if ((op & 0x80) != 0 && seg.size() >= 4)
                    std::memcpy(seg.data(), &kConv, 4); // ikcp 的段头以 conv 开头（小端）
                if (session->Input(seg, now) > 0)
                    __builtin_trap(); // 0 = 接受，负数 = 丢弃
                break;
            }
            case 1:
                if (i >= size)
                    break;
                now += data[i++];
                session->Update(now);
                break;
            case 2:
            {
                if (i >= size)
                    break;
                const std::size_t len = static_cast<std::size_t>(data[i++]) * 8;
                msg.assign(len, std::byte{0x5A});
                std::uint32_t fragments = 0;
                if (session->Send(msg, fragments) == 0 && fragments < 1)
                    __builtin_trap();
                break;
            }
            case 3:
                for (;;)
                {
                    const int sz = session->PeekSize();
                    if (sz < -1)
                        __builtin_trap();
                    if (sz < 0)
                        break;
                    std::vector<std::byte> out(static_cast<std::size_t>(sz));
                    if (session->Recv(out) != sz)
                        __builtin_trap();
                }
                break;
            case 4:
                session->Flush(now);
                break;
            default:
                break;
        }
        CheckConsistent(*session, now);
    }
    return 0;
}
