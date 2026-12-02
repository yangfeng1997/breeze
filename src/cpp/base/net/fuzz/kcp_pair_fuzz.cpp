// libFuzzer：两个 KcpSession 经一条由输入控制的网络互连——段可以被丢、复制、乱序，时间由输入推进。
// 与 kcp_session_fuzz 的区别：那个只喂垃圾看崩不崩；这里两端都是诚实的，检查的是"可靠有序"这个承诺本身。
// 默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
// ikcp 在 fuzz 构建里是带插桩的那一份（见 CMakeLists.txt），所以覆盖率反馈与 asan 进得到它里面。
//
// 属性（每个方向各一份）：
//   1. 安全性：对端收到的消息序列，必须是已发送序列的前缀——逐条逐字节相同，不多、不乱序、不重复、不损坏。
//   2. 活性：网络之后恢复正常（只按先进先出原样送达、不再丢 / 复制 / 乱序），已发送的消息必须全部送到。
//      任何一端被 KCP 判死（同一个段重传超过 dead_link，Dead()）就不检查活性——那是合法的放弃。
// 输入第 0 字节选传输参数（mtu / 窗口 / 快速重传 / 拥塞控制），其余是操作流：
//   0 / 1  A / B 发一条消息：下一个字节 × 8 是长度（含空消息，跨多个分段）
//   2 / 3  从 A→B / B→A 的在途段里取一个送达：下一个字节选哪一个（乱序）；高位置位 = 送达之后保留（复制），次高位置位 = 丢掉不送
//   4      时间前进：下一个字节毫秒，两端 Update
//   5      两端把已收到的消息取走并核对
// 跑法：  ./kcp_pair_fuzz corpus/ -max_len=2048

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <span>
#include <vector>

#include "base/net/kcp/internal/kcp_session.h"
#include "base/net/kcp/kcp_options.h"
#include "base/net/kcp/kcp_protocol.h"

using namespace breeze;

namespace
{

constexpr std::uint32_t kConv = 0x5eed1234;
constexpr std::size_t kMaxInFlight = 2048; // 在途段上限：超过就丢最旧的（等价于网络丢包）
constexpr std::size_t kMaxMessages = 48;   // 每个方向最多发这么多条，控制单次执行的耗时

using Bytes = std::vector<std::byte>;

[[noreturn]] void Fail(const char* what)
{
    std::fprintf(stderr, "kcp_pair_fuzz: 属性不成立：%s\n", what);
    std::abort();
}

struct Side
{
    std::unique_ptr<KcpSession> session;
    std::deque<Bytes> out;  // 这一端发出、还没送到对端的段
    std::vector<Bytes> sent; // 这一端成功交给 Send 的消息
    std::vector<Bytes> got;  // 这一端收到的消息（来自对端）
};

void OnOutput(void* user, std::span<const std::byte> seg)
{
    auto* q = static_cast<std::deque<Bytes>*>(user);
    if (q->size() >= kMaxInFlight)
        q->pop_front();
    q->emplace_back(seg.begin(), seg.end());
}

Bytes MakeMessage(int who, std::size_t index, std::size_t len)
{
    Bytes m(len);
    for (std::size_t i = 0; i < len; ++i)
        m[i] = static_cast<std::byte>((index * 131 + i * 7 + static_cast<std::size_t>(who) * 17) & 0xFF);
    if (len >= 2)
    {
        m[0] = static_cast<std::byte>(who); // 谁发的、第几条：串到别的消息或别的方向一眼就看出来
        m[1] = static_cast<std::byte>(index & 0xFF);
    }
    return m;
}

// 取走并核对：peer 是消息的来源（sent 在那一端），me 是收的这一端。
void Drain(Side& me, const Side& peer)
{
    for (;;)
    {
        const int sz = me.session->PeekSize();
        if (sz < -1)
            Fail("PeekSize < -1");
        if (sz < 0)
            return;
        Bytes buf(static_cast<std::size_t>(sz));
        if (me.session->Recv(buf) != sz)
            Fail("Recv 的长度与 PeekSize 不符");
        const std::size_t k = me.got.size();
        if (k >= peer.sent.size())
            Fail("收到的消息比对端发出的还多");
        if (buf != peer.sent[k])
            Fail("收到的消息与对端第 k 条发出的不同（乱序 / 重复 / 损坏）");
        me.got.push_back(std::move(buf));
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size < 1)
        return 0;
    KcpOptions o;
    o.mtu = (data[0] & 1) != 0 ? 1400 : kcp::kMinMtu;
    o.send_window = (data[0] & 2) != 0 ? 256 : 8;
    o.recv_window = (data[0] & 4) != 0 ? 256 : 128;
    o.fast_resend = (data[0] & 8) != 0 ? 2 : 0;
    o.no_congestion_control = (data[0] & 16) != 0;
    o.nodelay = (data[0] & 32) != 0;
    if (!o.Valid())
        return 0;

    Side ep[2];
    for (int i = 0; i < 2; ++i)
    {
        ep[i].session = KcpSession::Create(kConv, o, &OnOutput, &ep[i].out);
        if (ep[i].session == nullptr)
            return 0;
    }
    std::uint32_t now = 1000;
    ep[0].session->Update(now);
    ep[1].session->Update(now);

    const auto deliver = [&](int from, std::size_t pick, bool keep, bool drop)
    {
        Side& src = ep[from];
        if (src.out.empty())
            return;
        const std::size_t idx = pick % src.out.size();
        Bytes seg = src.out[idx];
        if (!keep || drop)
            src.out.erase(src.out.begin() + static_cast<std::ptrdiff_t>(idx));
        if (drop)
            return;
        ep[1 - from].session->Input(seg, now); // 返回值不关心：对诚实对端的段不该失败，但属性靠下面的核对，不靠返回值
    };

    for (std::size_t i = 1; i < size;)
    {
        const std::uint8_t op = data[i++];
        switch (op % 6)
        {
            case 0:
            case 1:
            {
                if (i >= size)
                    break;
                const int who = op % 6;
                Side& me = ep[who];
                if (me.sent.size() >= kMaxMessages)
                {
                    ++i;
                    break;
                }
                const std::size_t len = static_cast<std::size_t>(data[i++]) * 8;
                Bytes m = MakeMessage(who, me.sent.size(), len);
                std::uint32_t frags = 0;
                if (me.session->Send(m, frags) == 0)
                    me.sent.push_back(std::move(m));
                break;
            }
            case 2:
            case 3:
            {
                if (i >= size)
                    break;
                const std::uint8_t arg = data[i++];
                deliver(op % 6 - 2, arg & 0x3F, (arg & 0x80) != 0, (arg & 0x40) != 0);
                break;
            }
            case 4:
                if (i >= size)
                    break;
                now += data[i++];
                ep[0].session->Update(now);
                ep[1].session->Update(now);
                break;
            case 5:
                Drain(ep[0], ep[1]);
                Drain(ep[1], ep[0]);
                break;
        }
    }
    Drain(ep[0], ep[1]);
    Drain(ep[1], ep[0]);

    static const bool verbose = std::getenv("KCP_PAIR_VERBOSE") != nullptr; // 复现某个输入时看恢复是怎么推进的
    std::size_t last_got[2] = {ep[0].got.size(), ep[1].got.size()};
    // 活性：网络恢复，只按先进先出原样送达。时间按 500ms 一步，最多 400 秒虚拟时间，全部送到就提前结束。
    // 预算要大于 ikcp 的两个上限：RTO 最大 60 秒，零窗口探测间隔最大 120 秒（IKCP_PROBE_LIMIT）——对端通告的窗口为 0 时，
    // 窗口重新打开的那个通告若丢了，发送端要等下一次探测才知道，最坏近 2 分钟（原来的 100 秒预算会把这种慢恢复当成卡死）。
    for (int round = 0; round < 800; ++round)
    {
        if (ep[0].got.size() == ep[1].sent.size() && ep[1].got.size() == ep[0].sent.size())
            break;
        if (ep[0].session->Dead() || ep[1].session->Dead())
            return 0; // 被判死：合法的放弃，不检查活性
        now += 500;
        ep[0].session->Update(now);
        ep[1].session->Update(now);
        for (int pass = 0; pass < 8 && (!ep[0].out.empty() || !ep[1].out.empty()); ++pass)
        {
            for (int from = 0; from < 2; ++from)
            {
                std::deque<Bytes> batch;
                batch.swap(ep[from].out);
                for (const Bytes& seg : batch)
                    ep[1 - from].session->Input(seg, now);
            }
        }
        Drain(ep[0], ep[1]);
        Drain(ep[1], ep[0]);
        if (verbose && (ep[0].got.size() != last_got[0] || ep[1].got.size() != last_got[1]))
        {
            std::fprintf(stderr, "  恢复阶段 t=+%.1fs：A 收到 %zu/%zu，B 收到 %zu/%zu  WaitSnd A=%u B=%u\n", round * 0.5,
                         ep[0].got.size(), ep[1].sent.size(), ep[1].got.size(), ep[0].sent.size(), ep[0].session->WaitSnd(),
                         ep[1].session->WaitSnd());
            last_got[0] = ep[0].got.size();
            last_got[1] = ep[1].got.size();
        }
    }
    if (ep[0].session->Dead() || ep[1].session->Dead())
        return 0;
    if (ep[0].got.size() != ep[1].sent.size() || ep[1].got.size() != ep[0].sent.size())
    {
        for (int i = 0; i < 2; ++i)
            std::fprintf(stderr,
                         "  端 %c：发出 %zu 条、收到 %zu 条（对端发出 %zu）  WaitSnd=%u Queued=%u NeedsUpdate=%d Dead=%d\n",
                         'A' + i, ep[i].sent.size(), ep[i].got.size(), ep[1 - i].sent.size(), ep[i].session->WaitSnd(),
                         ep[i].session->QueuedSegments(), ep[i].session->NeedsUpdate() ? 1 : 0,
                         ep[i].session->Dead() ? 1 : 0);
        std::fprintf(stderr, "  参数：mtu=%u send_window=%u recv_window=%u fast_resend=%d nocwnd=%d nodelay=%d\n", o.mtu,
                     o.send_window, o.recv_window, o.fast_resend, o.no_congestion_control ? 1 : 0, o.nodelay ? 1 : 0);
        Fail("网络恢复之后仍有消息没有送到（活性）");
    }
    return 0;
}
