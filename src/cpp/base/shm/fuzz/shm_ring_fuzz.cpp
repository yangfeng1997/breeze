// libFuzzer：共享内存环的消费者一侧。环里的游标与记录头 / 载荷全是对端写的，不可信（设计文档 §7、§6.5）。
// 默认不构建：-DBREEZE_BUILD_FUZZ=ON，配合 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，需要 clang。
//
// 输入：byte0 = 模式位，[1,9) / [9,17) = 两个 64 位数，其余是放进环数据区的字节。
//   模式 bit0：1 = 两个数原样当 read_idx / write_idx（倒退、超过容量、没对齐都有）；0 = 按容量折成"对齐的、write 不超前 read 一圈"的合法游标，
//              这样记录区的内容才有机会被解析到。
//   模式 bit1：Peek 到的记录先 MarkInflight 再 Pop，并让 inflight_idx 从 read_idx 起步（走接手逻辑 RecoverFromCrash）。
// 检查：消费者 Peek 返回 kOk 时，长度不超过 max_payload，载荷必须整个落在映射 [data, data + 2 × capacity) 之内，并且每个字节都能读
// （越界是 SIGSEGV，libFuzzer 当崩溃报）。其余（kEmpty / kCorrupt）都是合法结局。
// 通道只建一次（memfd + 镜像映射太贵），每次执行前清零环数据并重置游标，保证每个输入可单独复现。
// 跑法：  ./shm_ring_fuzz corpus/ -max_len=9000

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "base/shm/shm_channel.h"
#include "base/shm/shm_defs.h"
#include "base/shm/shm_ring.h"

using namespace breeze::shm;

namespace
{

struct Fixture
{
    ShmChannel ch;
    std::byte* base = nullptr; // 环数据区的镜像映射起点，[0, 2 × capacity) 可访问
    std::uint64_t capacity = 0;
    std::uint32_t max_payload = 0;
};

Fixture MakeFixture()
{
    Fixture f;
    ChannelOptions o; // 默认 16 MiB：每次执行都要清零，用最小的 1 MiB
    o.tx_capacity = kMinRingCapacity;
    o.rx_capacity = kMinRingCapacity;
    auto ch = ShmChannel::Create(o);
    if (!ch.has_value())
    {
        std::fprintf(stderr, "ShmChannel::Create 失败 errno=%d\n", ch.error());
        std::abort();
    }
    f.ch = std::move(*ch);
    f.capacity = f.ch.layout().tx.capacity;
    f.max_payload = f.ch.layout().tx.max_payload;
    // 全新的环：第一条记录就在偏移 0，载荷指针往前 16 字节就是数据区起点。
    RingProducer p = f.ch.TxProducer();
    const Reserved r = p.TryReserve(8);
    if (r.status != ReserveStatus::kOk)
        std::abort();
    f.base = r.payload.data() - kRecordHeaderSize;
    return f; // 没有 Commit：write_idx 仍是 0，每次执行前反正会重置
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static Fixture f = MakeFixture();
    if (size < 17)
        return 0;
    const std::uint8_t mode = data[0];
    std::uint64_t a = 0;
    std::uint64_t b = 0;
    std::memcpy(&a, data + 1, 8);
    std::memcpy(&b, data + 9, 8);

    const std::uint64_t cap = f.capacity;
    std::uint64_t r;
    std::uint64_t w;
    if ((mode & 1) != 0)
    {
        r = a;
        w = b;
    }
    else
    {
        r = (a & 0xFFFFFFFFFFULL) & ~std::uint64_t{kRecordAlign - 1};
        w = r + ((b % (cap + 1)) & ~std::uint64_t{kRecordAlign - 1});
    }

    // 环数据区清零，再从 read_idx 对应的偏移起放输入里剩下的字节（镜像映射，越过 capacity 的部分自动回到开头）。
    std::memset(f.base, 0, cap);
    const std::size_t body = std::min<std::size_t>(size - 17, 8192);
    std::memcpy(f.base + (r & (cap - 1)), data + 17, body);

    RingControl& ctl = f.ch.tx_control();
    ctl.write_idx.store(w, std::memory_order_relaxed);
    ctl.read_idx.store(r, std::memory_order_relaxed);
    ctl.inflight_idx.store((mode & 2) != 0 ? r : kNoInflight, std::memory_order_relaxed);
    ctl.consumer_sleeping.store(0, std::memory_order_relaxed);

    RingConsumer c = f.ch.TxConsumer();
    if ((mode & 2) != 0)
        (void)c.RecoverFromCrash();
    for (int i = 0; i < 32; ++i)
    {
        RecordView v;
        if (c.Peek(v) != PeekStatus::kOk)
            break;
        if (v.len > f.max_payload)
            __builtin_trap();
        const std::byte* lo = f.base;
        const std::byte* hi = f.base + 2 * cap;
        if (v.payload < lo + kRecordHeaderSize || v.payload + v.len > hi)
            __builtin_trap(); // 载荷跑出了映射
        volatile std::byte sink{};
        for (std::uint32_t k = 0; k < v.len; ++k)
            sink = sink ^ v.payload[k];
        if ((mode & 2) != 0)
            c.MarkInflight(v);
        c.Pop();
    }
    return 0;
}
