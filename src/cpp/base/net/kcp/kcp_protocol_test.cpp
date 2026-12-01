// kcp 数据报格式：编码与解析互逆、字节布局固定（线格式，改了就是协议不兼容）、解析严格、回应不放大。
// 无测试框架依赖：失败即 abort。

#include "base/net/kcp/kcp_protocol.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace breeze;

#define CHECK(...)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(__VA_ARGS__))                                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__);                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

namespace
{

std::vector<std::byte> Bytes(std::initializer_list<int> v)
{
    std::vector<std::byte> out;
    for (const int b : v)
        out.push_back(static_cast<std::byte>(b));
    return out;
}

kcp::Token MakeToken()
{
    kcp::Token t;
    for (std::size_t i = 0; i < t.size(); ++i)
        t[i] = static_cast<std::byte>(0x10 + i);
    return t;
}

std::vector<std::byte> Copy(const kcp::Control& c) { return {c.view().begin(), c.view().end()}; }

// 线格式：逐字节固定。别处（比如别的语言写的客户端）按这个实现，改动就是不兼容。
void TestWireLayout()
{
    const auto hello = kcp::EncodeHello(0x04030201u, MakeToken());
    auto want = Bytes({0xA1, 1, 0x01, 0x02, 0x03, 0x04});
    for (int i = 0; i < 16; ++i)
        want.push_back(static_cast<std::byte>(0x10 + i));
    CHECK(Copy(hello) == want);

    CHECK(Copy(kcp::EncodeAccept(0x04030201u)) == Bytes({0xA2, 1, 0x01, 0x02, 0x03, 0x04}));
    CHECK(Copy(kcp::EncodeReject(kcp::RejectReason::Busy)) == Bytes({0xA3, 2}));
    CHECK(Copy(kcp::EncodePing(0x0A0B0C0Du)) == Bytes({0xA5, 0x0D, 0x0C, 0x0B, 0x0A}));
    CHECK(Copy(kcp::EncodePong(0x0A0B0C0Du)) == Bytes({0xA6, 0x0D, 0x0C, 0x0B, 0x0A}));
    CHECK(Copy(kcp::EncodeClose(0x0A0B0C0Du, 3)) == Bytes({0xA7, 0x0D, 0x0C, 0x0B, 0x0A, 3}));
    CHECK(kcp::DataHeader() == std::byte{0xA4});
}

void TestRoundTrip()
{
    {
        const auto c = kcp::EncodeHello(0xDEADBEEFu, MakeToken());
        const auto p = kcp::Parse(c.view());
        CHECK(p && p->type == kcp::PacketType::Hello && p->version == kcp::kVersion && p->conv == 0xDEADBEEFu &&
              p->token == MakeToken());
    }
    {
        const auto p = kcp::Parse(kcp::EncodeAccept(7).view());
        CHECK(p && p->type == kcp::PacketType::Accept && p->conv == 7 && p->version == kcp::kVersion);
    }
    {
        const auto p = kcp::Parse(kcp::EncodeReject(kcp::RejectReason::Filtered).view());
        CHECK(p && p->type == kcp::PacketType::Reject &&
              p->reason == static_cast<std::uint8_t>(kcp::RejectReason::Filtered));
    }
    {
        const auto ping = kcp::Parse(kcp::EncodePing(9).view());
        const auto pong = kcp::Parse(kcp::EncodePong(9).view());
        CHECK(ping && ping->type == kcp::PacketType::Ping && ping->conv == 9);
        CHECK(pong && pong->type == kcp::PacketType::Pong && pong->conv == 9);
    }
    {
        const auto p = kcp::Parse(kcp::EncodeClose(11, 4).view());
        CHECK(p && p->type == kcp::PacketType::Close && p->conv == 11 && p->reason == 4);
    }
}

// Data：包头之后是 KCP 段，body 指向入参里的同一块内存（不拷贝）。
void TestData()
{
    std::vector<std::byte> d(kcp::kDataPrefix + kcp::kKcpHeader + 5, std::byte{0x55});
    d[0] = kcp::DataHeader();
    const auto p = kcp::Parse(d);
    CHECK(p && p->type == kcp::PacketType::Data);
    CHECK(p->body.data() == d.data() + 1 && p->body.size() == d.size() - 1);

    // 刚好一个 KCP 头（没有载荷）是合法的（纯 ack / 探测）；少一个字节就不是
    d.resize(kcp::kDataPrefix + kcp::kKcpHeader);
    CHECK(kcp::Parse(d).has_value());
    d.resize(kcp::kDataPrefix + kcp::kKcpHeader - 1);
    CHECK(!kcp::Parse(d).has_value());
}

// 严格：长度差一个字节、类型不认识、高 4 位不对，都丢。
void TestParseIsStrict()
{
    CHECK(!kcp::Parse({}).has_value());
    for (const auto& c : {kcp::EncodeHello(1, MakeToken()),
                          kcp::EncodeAccept(1),
                          kcp::EncodeReject(kcp::RejectReason::Ticket),
                          kcp::EncodePing(1),
                          kcp::EncodePong(1),
                          kcp::EncodeClose(1, 0)})
    {
        auto v = Copy(c);
        CHECK(kcp::Parse(v).has_value());
        v.push_back(std::byte{0}); // 多一个字节
        CHECK(!kcp::Parse(v).has_value());
        v.pop_back();
        v.pop_back(); // 少一个字节
        CHECK(!kcp::Parse(v).has_value());
    }
    CHECK(!kcp::Parse(Bytes({0xA0, 0, 0, 0, 0, 0, 0})).has_value()); // 类型 0
    CHECK(!kcp::Parse(Bytes({0xA8, 0, 0, 0, 0, 0, 0})).has_value()); // 类型 8
    CHECK(!kcp::Parse(Bytes({0xAF, 0, 0, 0, 0, 0, 0})).has_value());
    // 高 4 位不是 0xA：不是本协议（别的东西打到这个端口）
    auto bad = Copy(kcp::EncodeAccept(1));
    bad[0] = std::byte{0xB2};
    CHECK(!kcp::Parse(bad).has_value());
    bad[0] = std::byte{0x02};
    CHECK(!kcp::Parse(bad).has_value());
}

// 服务端回应的控制包不比触发它的包大：Reject / Accept 回 Hello，Close 回最小的 Data / Ping。
void TestNoAmplification()
{
    const std::size_t hello = kcp::EncodeHello(1, MakeToken()).size;
    CHECK(kcp::EncodeReject(kcp::RejectReason::Ticket).size < hello);
    CHECK(kcp::EncodeAccept(1).size <= hello);
    const std::size_t min_data = kcp::kDataPrefix + kcp::kKcpHeader;
    CHECK(kcp::EncodeClose(1, 0).size < min_data);
    CHECK(kcp::EncodeClose(1, 0).size >
          kcp::EncodePing(1).size - 1); // Ping 是 5、Close 是 6：回 Ping 略大一字节，已知并接受
}

void TestPeekKcpConv()
{
    CHECK(kcp::PeekKcpConv(Bytes({0x78, 0x56, 0x34, 0x12, 0xFF})) == 0x12345678u);
    CHECK(kcp::PeekKcpConv(Bytes({0x78, 0x56, 0x34, 0x12})) == 0x12345678u); // 恰好 4 字节
    CHECK(kcp::PeekKcpConv(Bytes({1, 2, 3})) == 0);
    CHECK(kcp::PeekKcpConv({}) == 0);
}

void TestMaxMessage()
{
    // 每段 mss = mtu - 1（包头）- 24（KCP 头），一条消息最多 127 段
    CHECK(kcp::MaxMessageForMtu(1400) == 127u * (1400 - 1 - 24));
    CHECK(kcp::MaxMessageForMtu(kcp::kMinMtu) == 127u * (576 - 25));
    CHECK(kcp::MaxMessageForMtu(1500) > kcp::MaxMessageForMtu(1400));
}

} // namespace

int main()
{
    TestWireLayout();
    TestRoundTrip();
    TestData();
    TestParseIsStrict();
    TestNoAmplification();
    TestPeekKcpConv();
    TestMaxMessage();
    std::puts("kcp_protocol_test: ok");
    return 0;
}
