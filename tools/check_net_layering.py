#!/usr/bin/env python3
"""网络库分层检查：平台等待与 socket 收发只准出现在该出现的地方。

用法：
  python3 -I tools/check_net_layering.py <src/cpp 目录>      扫描生产源码，违规则退出码 1
  python3 -I tools/check_net_layering.py --selftest         用内置的正反样例验证规则本身没有悄悄失效

规则（扫描前先剥掉注释与字符串字面量——注释里写 “epoll” 的文件有几十个，不能按子串匹配）：
  1. epoll：`<sys/epoll.h>`、`EPOLL*`、`epoll_ctl / epoll_wait / epoll_create1 / epoll_event …` 只许出现在 base/net/loop/poller/epoll_poller.*。
  2. poll：`poll() / ppoll() / struct pollfd` 只许出现在 base/net/loop/poller/poll_poller.*。`POLLIN` 等位宏是事件位的中立词汇，到处可用。
  3. 具体 Poller 头：`loop/poller/epoll_poller.h`、`poll_poller.h` 只准被它们自己、loop/poller.cpp 引用；
     别的代码只认 Poller，不认识具体实现。
  4. 协议核心与 loop 不直接收发：stream_connection.* / plain_stream_connection.h / layered_stream_connection.* / event_loop.*
     里不许出现 ::read / ::readv / ::recv / ::send / ::sendmsg / ::shutdown / ::accept(4) / ::connect / ::write 这类直接调用，
     收发经 sock::（socket/socket_io.h）。平台 socket 辅助代码（socket/、stream/internal/stream_socket.*、fd_passing 等）与测试不受限。

不扫描：*_test.cpp、base/net/testing/、fuzz/ 目录、bench/。
例外清单（EXCEPTIONS）逐项写明理由；没有例外时保持为空，不要为了通过而放宽规则。
"""

import re
import sys
from pathlib import Path

NET_ROOTS = ("base/net/", "framework/net/")
SCAN_SUFFIXES = (".h", ".cpp")

EPOLL_ALLOWED = ("base/net/loop/poller/epoll_poller.",)
POLL_ALLOWED = ("base/net/loop/poller/poll_poller.",)
# 具体 Poller 头允许被谁引用（前缀或完整路径）。
POLLER_HEADER_ALLOWED = (
    "base/net/loop/poller/epoll_poller.",
    "base/net/loop/poller/poll_poller.",
    "base/net/loop/poller.cpp",
)
# 协议核心与 loop：不直接收发。
CORE_FILES = (
    "base/net/stream/internal/stream_connection.h",
    "base/net/stream/internal/stream_connection.cpp",
    "base/net/stream/internal/plain_stream_connection.h",
    "base/net/stream/internal/layered_stream_connection.h",
    "base/net/stream/internal/layered_stream_connection.cpp",
    "base/net/loop/event_loop.h",
    "base/net/loop/event_loop.cpp",
)

# (规则名, 相对路径) -> 理由。每一项都要写明为什么它不违背规则的本意，不要为了通过而往里加。
EXCEPTIONS: dict[tuple[str, str], str] = {
    # ShmChannelClient::Connect 是启动时的阻塞握手：对一个 fd 做带截止时间的一次性 poll(2) 等待（WaitFd），
    # 不经 EventLoop，也不是事件后端；规则 2 防的是“有人把 poll 当另一个事件后端到处用”。
    ("poll", "base/net/agent/shm/shm_channel_client.cpp"): "阻塞握手里的一次性限时等待，不是事件后端",
}

EPOLL_RE = re.compile(r"\b(EPOLL[A-Z_0-9]*|epoll_(?:ctl|wait|pwait2?|create1?|event|data)\b|sys/epoll\.h)")
POLL_CALL_RE = re.compile(r"(?<![\w.>])(?:::)?(?:poll|ppoll)\s*\(|\bpollfd\b")
POLLER_INCLUDE_RE = re.compile(r'#\s*include\s*["<]base/net/loop/poller/(?:epoll|poll)_poller\.h[">]')
RAW_IO_RE = re.compile(
    r"(?<![\w>.])::(?:read|readv|recv|recvfrom|recvmsg|send|sendto|sendmsg|shutdown|accept4?|connect|write|writev)\s*\("
)

_STRIP_RE = re.compile(r"""//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'""", re.S)


def strip_comments_and_strings(text: str) -> str:
    """把注释与字符串字面量换成空白，保留换行（行号不变）。#include 的 <...> 不受影响。"""

    def blank(m: re.Match) -> str:
        return re.sub(r"[^\n]", " ", m.group(0))

    # #include "base/net/loop/poller/epoll_poller.h" 的引号路径要保留给规则 3：先把它们摘出来不被当成字符串剥掉
    keep = {}

    def protect(m: re.Match) -> str:
        key = f"\x00INC{len(keep)}\x00"
        keep[key] = m.group(0)
        return key

    protected = re.sub(r'#\s*include\s*"[^"\n]*"', protect, text)
    stripped = _STRIP_RE.sub(blank, protected)
    for key, original in keep.items():
        stripped = stripped.replace(key, original)
    return stripped


def is_scanned(rel: str) -> bool:
    if not rel.endswith(SCAN_SUFFIXES):
        return False
    if not rel.startswith(NET_ROOTS):
        return False
    if rel.endswith("_test.cpp") or "/testing/" in rel or "/fuzz/" in rel:
        return False
    return True


def starts_with_any(rel: str, prefixes) -> bool:
    return any(rel == p or rel.startswith(p) for p in prefixes)


def check_text(rel: str, text: str) -> list[str]:
    """返回该文件的违规描述（空 = 干净）。"""
    code = strip_comments_and_strings(text)
    problems = []

    def report(rule: str, regex: re.Pattern, why: str):
        if (rule, rel) in EXCEPTIONS:
            return
        for lineno, line in enumerate(code.split("\n"), 1):
            m = regex.search(line)
            if m:
                problems.append(f"{rel}:{lineno}: [{rule}] {why}：{m.group(0).strip()}")

    if not starts_with_any(rel, EPOLL_ALLOWED):
        report("epoll", EPOLL_RE, "epoll 的头 / 位 / 系统调用只许出现在 base/net/loop/poller/epoll_poller.*")
    if not starts_with_any(rel, POLL_ALLOWED):
        report("poll", POLL_CALL_RE, "poll() / ppoll() / pollfd 只许出现在 base/net/loop/poller/poll_poller.*")
    if not starts_with_any(rel, POLLER_HEADER_ALLOWED):
        report("poller-include", POLLER_INCLUDE_RE, "具体 Poller 头只准被 Poller 的实现自己与 loop/poller.cpp 引用")
    if rel in CORE_FILES:
        report("raw-io", RAW_IO_RE, "协议核心与 loop 不直接收发，经 sock::（socket/socket_io.h）")
    return problems


def scan(root: Path) -> list[str]:
    problems = []
    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(root).as_posix()
        if not is_scanned(rel):
            continue
        problems.extend(check_text(rel, path.read_text(encoding="utf-8", errors="replace")))
    return problems


# ---- 自检：规则必须能抓到违规，也不能误伤合规写法 ----

SELFTEST_BAD = [
    # (相对路径, 内容, 期望命中的规则)
    ("base/net/stream/internal/connector.cpp", "#include <sys/epoll.h>\n", "epoll"),
    ("base/net/stream/internal/connector.cpp", "int f() { return EPOLLIN; }\n", "epoll"),
    ("base/net/loop/event_loop.cpp", "void g(int fd) { ::epoll_ctl(fd, 1, 2, nullptr); }\n", "epoll"),
    ("base/net/rudp/internal/udp_socket.cpp", "void g() { struct pollfd p; ::poll(&p, 1, 0); }\n", "poll"),
    ("base/net/stream/internal/acceptor.cpp", '#include "base/net/loop/poller/epoll_poller.h"\n', "poller-include"),
    ("base/net/loop/event_loop.cpp", '#include "base/net/loop/poller/poll_poller.h"\n', "poller-include"),
    ("base/net/stream/internal/stream_connection.cpp", "void g(int fd, char* b) { ::read(fd, b, 1); }\n", "raw-io"),
    ("base/net/stream/internal/layered_stream_connection.cpp", "void g(int fd) { ::sendmsg(fd, nullptr, 0); }\n", "raw-io"),
    ("base/net/stream/internal/plain_stream_connection.h", "inline void g(int fd) { ::shutdown(fd, 1); }\n", "raw-io"),
    ("base/net/loop/event_loop.cpp", "void g(int fd) { ::write(fd, nullptr, 0); }\n", "raw-io"),
]
SELFTEST_GOOD = [
    # 注释与字符串里的字样不算
    ("base/net/stream/internal/connector.cpp", "// 登记 epoll 的 EPOLLIN，::epoll_ctl\nint x = 0;\n"),
    ("base/net/stream/internal/connector.cpp", '/* EPOLLOUT ::read( */ const char* s = "epoll_wait ::send(";\n'),
    # 事件位宏是中立词汇，到处可用
    ("base/net/stream/internal/acceptor.cpp", "int ev = POLLIN | POLLRDHUP;\n"),
    # 后端自己可以用自己的系统调用
    ("base/net/loop/poller/epoll_poller.cpp", "#include <sys/epoll.h>\nint f() { return ::epoll_wait(1, nullptr, 0, 0); }\n"),
    ("base/net/loop/poller/poll_poller.cpp", "int f(struct pollfd* p) { return ::poll(p, 1, 0); }\n"),
    ("base/net/loop/poller.cpp", '#include "base/net/loop/poller/epoll_poller.h"\n'),
    # 协议核心里调用 sock:: 封装不算（不是 :: 全局调用）
    ("base/net/stream/internal/stream_connection.cpp", "void g() { sock::Read(1, nullptr, 0); sock::Send(1, nullptr, 0, 0); }\n"),
    ("base/net/stream/internal/stream_connection.cpp", "void g() { sock::Accept(1, a, b); stream.write(1); }\n"),
    # 非核心文件的平台 socket 辅助代码不受 raw-io 限制
    ("base/net/stream/internal/stream_socket.cpp", "int f(int fd) { return ::connect(fd, nullptr, 0); }\n"),
    # 测试、testing/ 不扫描
    ("base/net/stream/stream_server_test.cpp", "#include <sys/epoll.h>\n"),
    ("base/net/testing/net_test_util.h", "inline int f() { return EPOLLIN; }\n"),
]


def selftest() -> int:
    failed = 0
    for rel, text, rule in SELFTEST_BAD:
        if not is_scanned(rel):
            print(f"自检写错了：{rel} 不在扫描范围内", file=sys.stderr)
            failed += 1
            continue
        hits = check_text(rel, text)
        if not any(f"[{rule}]" in h for h in hits):
            print(f"自检失败：规则 [{rule}] 没有抓到违规样例 {rel!r}: {text!r}", file=sys.stderr)
            failed += 1
    for rel, text in SELFTEST_GOOD:
        hits = check_text(rel, text) if is_scanned(rel) else []
        if hits:
            print(f"自检失败：合规样例被误伤 {rel!r}: {text!r} -> {hits}", file=sys.stderr)
            failed += 1
    if failed:
        return 1
    print(f"check_net_layering selftest: ok（{len(SELFTEST_BAD)} 个违规样例、{len(SELFTEST_GOOD)} 个合规样例）")
    return 0


def main() -> int:
    if len(sys.argv) == 2 and sys.argv[1] == "--selftest":
        return selftest()
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    root = Path(sys.argv[1])
    problems = scan(root)
    if problems:
        print("\n".join(problems), file=sys.stderr)
        print(f"check_net_layering: {len(problems)} 处违规", file=sys.stderr)
        return 1
    print("check_net_layering: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
