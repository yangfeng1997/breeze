// 测试公共件：在 main 之前按环境变量 BREEZE_NET_TEST_BACKEND 切换进程级默认后端。
// 编进每个网络测试的可执行文件（breeze_net_test / breeze_net_module_test），所以 *_poll 变体不用改任何一个测试。
// 生产代码不读这个环境变量，也不链接本文件。

#include <cstdlib>
#include <cstring>

#include "base/net/io/event_backend_factory.h"

namespace
{

[[maybe_unused]] const bool kBackendFromEnv = []
{
    if (const char* v = std::getenv("BREEZE_NET_TEST_BACKEND"); v != nullptr)
    {
        if (std::strcmp(v, "poll") == 0)
            breeze::SetDefaultBackendKindForTest(breeze::BackendKind::Poll);
        else if (std::strcmp(v, "epoll") == 0)
            breeze::SetDefaultBackendKindForTest(breeze::BackendKind::Epoll);
    }
    return true;
}();

} // namespace
