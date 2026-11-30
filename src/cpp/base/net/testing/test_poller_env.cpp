// 测试公共件：在 main 之前按环境变量 BREEZE_NET_TEST_POLLER 切换进程级默认后端。
// 编进每个网络测试的可执行文件（breeze_net_test / breeze_net_module_test），所以 *_poll 变体不用改任何一个测试。
// 生产代码不读这个环境变量，也不链接本文件。

#include <cstdlib>
#include <cstring>

#include "base/net/loop/poller.h"

namespace
{

[[maybe_unused]] const bool kBackendFromEnv = []
{
    if (const char* v = std::getenv("BREEZE_NET_TEST_POLLER"); v != nullptr)
    {
        if (std::strcmp(v, "poll") == 0)
            breeze::Poller::SetDefaultKindForTest(breeze::Poller::Kind::Poll);
        else if (std::strcmp(v, "epoll") == 0)
            breeze::Poller::SetDefaultKindForTest(breeze::Poller::Kind::Epoll);
    }
    return true;
}();

} // namespace
