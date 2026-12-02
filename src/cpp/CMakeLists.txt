cmake_minimum_required(VERSION 3.31)
project(breeze LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)  # clangd 靠它找标准库与 -std

# 不用 C++ modules。开着的话 g++ 的 -fmodules-ts 依赖扫描遇到路径里的中文
# （仓库在 "源代码" 下）会报 "cannot determine '#include' translation"。
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# 二进制里不留构建机的绝对路径（含中文目录名）：__FILE__ 与 std::source_location 都按源码根相对化。
# 只影响这两处，不影响调试信息，gdb 找源码照常。日志里 %s 本来就只取文件名。
add_compile_options(-fmacro-prefix-map=${CMAKE_SOURCE_DIR}/=)

# 消毒器：-DBREEZE_SANITIZE=thread|address,undefined 等，见 CMakePresets 的 tsan / asan。
# 必须在所有 add_library / add_executable 之前，否则不作用于它们。
set(BREEZE_SANITIZE "" CACHE STRING "sanitizer 列表（-fsanitize= 的值）；留空则不开")
if(BREEZE_SANITIZE)
  add_compile_options(-fsanitize=${BREEZE_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${BREEZE_SANITIZE})
endif()
# 依赖无锁库的测试在 tsan 下要带压制清单（原因见 tsan.supp）；其它预设下为空，set_tests_properties 无副作用。
set(BREEZE_TEST_ENV "")
if(BREEZE_SANITIZE MATCHES "thread")
  set(BREEZE_TEST_ENV "TSAN_OPTIONS=suppressions=${CMAKE_SOURCE_DIR}/tsan.supp")
endif()

find_package(Threads REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
find_package(concurrentqueue CONFIG REQUIRED)
find_package(kcp CONFIG REQUIRED)                # kcp 内部用（ARQ，只在 breeze_net_kcp 里 PRIVATE 链接）
find_package(readerwriterqueue CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
# fmt 是格式化的事实标准（全仓库不用 std::format）；spdlog 本来就按 SPDLOG_FMT_EXTERNAL 链接它，
# 这里只是把直接依赖显式化，保证 find_package(fmt) 不依赖 spdlog 的传递关系。
find_package(fmt CONFIG REQUIRED)
# vcpkg 的 lua 端口经 wrapper 暴露成标准 FindLua 变量（LUA_INCLUDE_DIR / LUA_LIBRARIES）。
# 不用 find_package(Lua 5.5)：Lua 5.5 的 LUA_VERSION_MAJOR 是 LUAI_TOSTR(...)，FindLua 解析不了；
# 版本约束由 base/lua_binding/config.h 的 static_assert(LUA_VERSION_NUM >= 505) 负责。
find_package(Lua REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)  # configgen 是 Python 脚本

# 日志的编译期级别：Release 只剥离 TRACE，保留 DEBUG —— 线上排查常要临时打开 DEBUG，
# 编译期就去掉的话只能重新发版；TRACE 最啰嗦最热，剥掉没有代价。Debug 全保留。
# 运行时级别另由 LoggerConfig::level / SetLevel 控制。
# **只对用到日志宏的库/可执行文件调用**；测试目标不调用，保持全保留，否则断言 DEBUG 输出的用例会失败。
function(breeze_apply_log_level target)
  target_compile_definitions(${target} PRIVATE
    $<$<CONFIG:Release>:BREEZE_LOG_ACTIVE_LEVEL=BREEZE_LOG_LEVEL_DEBUG>)
endfunction()

set(APP_DIR framework/app)
set(ARGS_DIR base/args)
set(CONFIG_DIR base/config)
set(CONFIGGEN_DIR ${CMAKE_SOURCE_DIR}/../../tools/configgen)
set(CONFIG_SCHEMA_ROOT ${CMAKE_SOURCE_DIR}/../../config/schema)  # 真实 schema 与 options.proto
set(BREEZE_GEN_DIR ${CMAKE_SOURCE_DIR}/gen)  # 生成代码根目录，不进版本库
# 所有 include 都从 src/cpp 起算：#include "base/net/endpoint/endpoint.h"、#include "gen/config/net_config.h"。
# 不给各个库配自己的 include 目录，所以头文件名不必全局唯一，写成扁平名也编译不过。
include_directories(${CMAKE_SOURCE_DIR})
set(LOGGER_DIR base/logger)
set(KERNEL_DIR framework/kernel)
set(QUEUE_DIR base/queue)
set(BUFFER_DIR base/buffer)
set(THREAD_DIR base/thread)
set(SHM_DIR base/shm)
set(ASSERT_DIR base/assert)
set(BACKTRACE_DIR base/backtrace)
set(DEFER_DIR base/defer)
set(SINGLETON_DIR base/singleton)
set(NONCOPYABLE_DIR base/noncopyable)
set(STRING_DIR base/string)
set(RANDOM_DIR base/random)
set(TIME_DIR base/time)
set(TIMER_DIR base/timer)
set(CONTAINER_DIR base/container)
set(EVENT_DIR base/event)
set(HASH_DIR base/hash)
set(TIME_RECORD_DIR base/time_record)
set(BREEZE_LUA_BINDING_DIR base/lua_binding)
set(BREEZE_LUA_PB_DIR base/lua_pb)
set(METRICS_DIR base/metrics)
set(VARTYPE_DIR base/vartype)
set(URI_DIR base/uri)
set(FSM_DIR base/fsm)
set(NET_DIR base/net)
# net 的目录只用来按概念归类，不做访问控制：loop/（事件循环：EventLoop / EventLoopGroup、Poller / Channel（loop/poller/ 下是 epoll 与
# poll 两个实现）、连接表、统计）、
# socket/（UniqueFd、Endpoint 与 sockaddr 互转、按协议族建 socket）、endpoint/（地址与对端信息）、
# codec/（分帧）、connection/（连接及其回调 / 句柄 / 选项，IServer / IClient）、stream/（TCP / UDS 共用的字节流：
# 服务端 / 客户端基类，以及 Acceptor / Connector / StreamConnection 等实现）、tcp/、uds/、kcp/（每种传输一个目录：
# 端点、选项、服务端、客户端，以及各自专有的 socket 选项 / 会话 / 票据）。stream、kcp 的实现文件比公开文件多，放在各自的
# internal/ 里与公开的服务端 / 客户端 / 端点 / 选项分开看，同样不做访问控制。外部代码只该 include 公开头，
# 由 tools/check_includes.py 守着。
# 测试公共件（net_test_util.h）与跨组件的集成测试，只给测试用。
set(NET_TESTING_DIR ${NET_DIR}/testing)
set(NET_MODULE_DIR framework/net)

# CLI11 只 PRIVATE 链接：公开头文件不含它，使用方看不到这个依赖。
# internal/ 里的 args_impl.h 含 CLI11，所以只能 PRIVATE 链接；使用方只该 include args_parser.h。
add_library(breeze_args ${ARGS_DIR}/args_parser.cpp)
target_link_libraries(breeze_args PRIVATE CLI11::CLI11)
target_compile_options(breeze_args PRIVATE -Wall -Wextra)

# breeze_config_schema(<target> SCHEMA_DIR <dir> [GEN_SUBDIR <名>] [INCLUDE <dir>...])
# 用 tools/configgen 把目录下所有 schema（*.proto，不含 options.proto）生成 C++ 头文件，不进版本库。
# <target> 是 INTERFACE 库，自带 breeze_config：
#   给了 GEN_SUBDIR：生成到 ${BREEZE_GEN_DIR}/<名>/（src/cpp/gen/<名>/），从 src/cpp 起算，
#                    用 #include "gen/<名>/<schema 文件名>_config.h"。scripts/configure.py 也写这个目录。
#   没给：生成到构建目录，include 根就是它，用 #include "<schema 文件名>_config.h"（测试用的样例 schema 走这条）。
# schema 改了会自动重新生成；内容没变不重写文件，不会触发无谓的重编。
# options.proto（自定义 option）固定在 ${CONFIG_SCHEMA_ROOT}，会自动加进 proto 搜索路径。
# protoc 按 环境变量 PROTOC > PATH 上的 protoc / protoc.exe 查找；也可以 -DBREEZE_PROTOC=<路径> 指定。
set(BREEZE_PROTOC "" CACHE FILEPATH "protoc 的路径；留空则由 configgen 自己找")
function(breeze_config_schema target)
  cmake_parse_arguments(A "" "SCHEMA_DIR;GEN_SUBDIR" "INCLUDE" ${ARGN})
  file(GLOB schemas CONFIGURE_DEPENDS ${A_SCHEMA_DIR}/*.proto)
  list(FILTER schemas EXCLUDE REGEX "/options\\.proto$")
  if(A_GEN_SUBDIR)
    set(gen_dir ${BREEZE_GEN_DIR}/${A_GEN_SUBDIR})
    set(include_root "")
  else()
    set(gen_dir ${CMAKE_CURRENT_BINARY_DIR}/gen/${target})
    set(include_root ${gen_dir})
  endif()
  set(outputs)
  foreach(s ${schemas})
    get_filename_component(n ${s} NAME_WE)
    list(APPEND outputs ${gen_dir}/${n}_config.h)
  endforeach()
  set(extra_args)
  foreach(inc ${CONFIG_SCHEMA_ROOT} ${A_INCLUDE})
    list(APPEND extra_args -I ${inc})
  endforeach()
  if(BREEZE_PROTOC)
    list(APPEND extra_args --protoc ${BREEZE_PROTOC})
  endif()
  add_custom_command(OUTPUT ${outputs}
    COMMAND Python3::Interpreter ${CONFIGGEN_DIR}/configgen.py --schema-dir ${A_SCHEMA_DIR} ${extra_args}
            --cpp-out ${gen_dir}
    DEPENDS ${schemas} ${CONFIG_SCHEMA_ROOT}/options.proto ${CONFIGGEN_DIR}/configgen.py
    COMMENT "configgen: ${A_SCHEMA_DIR} -> ${gen_dir}"
    VERBATIM)
  add_custom_target(${target}_gen DEPENDS ${outputs})
  add_library(${target} INTERFACE)
  add_dependencies(${target} ${target}_gen)
  if(include_root)
    target_include_directories(${target} INTERFACE ${include_root})
  endif()
  target_link_libraries(${target} INTERFACE breeze_config)
endfunction()

# breeze_proto_descriptor(<target> [PROTO_DIR <dir>] [OUT_DIR <dir>] [NAME <file>] [INCLUDE <dir>...])
# 把 IDL 源（proto/*.proto）用 protoc 编成 FileDescriptorSet，供 base/lua_pb 启动时加载，
# 设计见 docs/Lua_pb库设计.md「描述符交付」。默认输入 <仓库根>/proto，输出 <仓库根>/run/proto/descriptor.pb
# （/run/ 已被 .gitignore 忽略，生成物不进版本库）。
# protoc 按 -DBREEZE_PROTOC=<路径> > PATH 上的 protoc / protoc.exe 查找；目录里没有 .proto 时不建目标。
# 目标不进 ALL：由使用方 add_dependencies 挂上去（现在还没有消费者）。
function(breeze_proto_descriptor target)
  cmake_parse_arguments(A "" "PROTO_DIR;OUT_DIR;NAME" "INCLUDE" ${ARGN})
  set(proto_dir ${A_PROTO_DIR})
  if(NOT proto_dir)
    set(proto_dir ${CMAKE_SOURCE_DIR}/../../proto)
  endif()
  # 调用方给的是相对路径（`set(BREEZE_LUA_PB_DIR base/lua_pb)`）：file(RELATIVE_PATH) 要求绝对路径，
  # 以前没有 protoc 时这里被跳过，所以直到机器上装了 protoc 才暴露。
  get_filename_component(proto_dir "${proto_dir}" ABSOLUTE)
  set(out_dir ${A_OUT_DIR})
  if(NOT out_dir)
    set(out_dir ${CMAKE_SOURCE_DIR}/../../run/proto)
  endif()
  get_filename_component(out_dir "${out_dir}" ABSOLUTE)
  set(out_name ${A_NAME})
  if(NOT out_name)
    set(out_name descriptor.pb)
  endif()

  file(GLOB schemas CONFIGURE_DEPENDS ${proto_dir}/*.proto)
  if(NOT schemas)
    message(STATUS "breeze_proto_descriptor: ${proto_dir} 下没有 .proto，跳过 ${target}")
    return()
  endif()

  if(BREEZE_PROTOC)
    set(protoc_exe ${BREEZE_PROTOC})
  else()
    find_program(protoc_exe NAMES protoc protoc.exe)
  endif()
  if(NOT protoc_exe)
    message(STATUS "breeze_proto_descriptor: 找不到 protoc（-DBREEZE_PROTOC=<路径> 可指定），跳过 ${target}")
    return()
  endif()

  # proto3 optional 从 protoc 3.15 起默认允许；更老的版本要显式打开（Ubuntu 22.04 的 apt protoc 是 3.12）。
  execute_process(COMMAND ${protoc_exe} --version OUTPUT_VARIABLE _protoc_version
                  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  string(REGEX MATCH "([0-9]+)\.([0-9]+)" _protoc_match "${_protoc_version}")
  set(protoc_optional_flag)
  if(CMAKE_MATCH_1 AND (CMAKE_MATCH_1 LESS 3 OR (CMAKE_MATCH_1 EQUAL 3 AND CMAKE_MATCH_2 LESS 15)))
    set(protoc_optional_flag --experimental_allow_proto3_optional)
    message(STATUS "breeze_proto_descriptor: protoc ${_protoc_version} 较老，加 ${protoc_optional_flag}")
  endif()

  set(out_file ${out_dir}/${out_name})
  file(MAKE_DIRECTORY ${out_dir})
  # 一律用相对 proto_dir 的路径，并在 proto_dir 下执行 protoc：
  # Windows 的 protoc 用 ANSI 解析 argv，绝对路径里的非 ASCII（本仓库在“源代码”目录下）会变成乱码。
  # quanta 的 proto/build.bat 也是靠"切到 proto 目录 + 相对文件名"规避同一个问题。
  file(RELATIVE_PATH rel_out ${proto_dir} ${out_file})
  set(inc_args -I .)
  foreach(inc ${A_INCLUDE})
    get_filename_component(inc_abs "${inc}" ABSOLUTE)
    file(RELATIVE_PATH rel_inc ${proto_dir} ${inc_abs})
    list(APPEND inc_args -I ${rel_inc})
  endforeach()
  set(rel_srcs)
  foreach(s ${schemas})
    file(RELATIVE_PATH rel_src ${proto_dir} ${s})
    list(APPEND rel_srcs ${rel_src})
  endforeach()
  add_custom_command(OUTPUT ${out_file}
    COMMAND ${protoc_exe} ${protoc_optional_flag} --descriptor_set_out=${rel_out} --include_imports
            ${inc_args} ${rel_srcs}
    DEPENDS ${schemas}
    WORKING_DIRECTORY ${proto_dir}
    COMMENT "protoc: ${proto_dir} -> ${out_file}"
    VERBATIM)
  add_custom_target(${target} DEPENDS ${out_file})
endfunction()

# yaml-cpp 只 PRIVATE：config.h 不含它。fmt 则出现在 config.h 的内联函数里，必须 PUBLIC 传给使用方。
add_library(breeze_config ${CONFIG_DIR}/config.cpp)
target_link_libraries(breeze_config PRIVATE yaml-cpp::yaml-cpp PUBLIC fmt::fmt)
target_compile_options(breeze_config PRIVATE -Wall -Wextra)

# spdlog 只 PRIVATE：logger.h / logger_macros.h 不含它，internal/ 里的头含它。
# fmt 是 PUBLIC：logger_macros.h 是公开头，宏展开成 ::fmt::format，使用方要能解析 <fmt/format.h> 并链接 fmt。
add_library(breeze_logger ${LOGGER_DIR}/logger.cpp)
target_link_libraries(breeze_logger PRIVATE spdlog::spdlog PUBLIC fmt::fmt)
target_compile_options(breeze_logger PRIVATE -Wall -Wextra)

# 无锁队列：模板必须在头文件里，所以 moodycamel 经 INTERFACE 传给使用方（与上面 PRIVATE 的 CLI11 不同）。
# 公开 API 不出现 moodycamel 的类型，以后换实现使用方不动。
add_library(breeze_queue INTERFACE)
target_link_libraries(breeze_queue INTERFACE
  concurrentqueue::concurrentqueue readerwriterqueue::readerwriterqueue Threads::Threads)

# 通用字节缓冲：SharedBuffer（引用计数的不可变字节块上的切片）与 Buffer（带读写游标的缓冲）。不认识网络，业务也能直接用；
# 只依赖标准库，不限平台。shared_buffer.cpp 用日志报编程错误，所以 breeze_logger 只 PRIVATE，使用方看不到这个依赖。
add_library(breeze_buffer ${BUFFER_DIR}/shared_buffer.cpp ${BUFFER_DIR}/buffer.cpp)
target_link_libraries(breeze_buffer PRIVATE breeze_logger)
target_compile_options(breeze_buffer PRIVATE -Wall -Wextra)
breeze_apply_log_level(breeze_buffer)

# 网络库只支持 Linux（epoll、UDS、SO_PEERCRED），其它平台不构建。
set(BREEZE_BUILD_NET OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(BREEZE_BUILD_NET ON)
endif()

# 小工具：DEFER、Singleton、NonCopyable。都只有头文件，只依赖标准库，不限平台。
add_library(breeze_defer INTERFACE)
add_library(breeze_singleton INTERFACE)
add_library(breeze_noncopyable INTERFACE)

# 时间：TimeUtil（纯函数的日期计算）、Now（帧缓存时钟、可模拟的逻辑时间）与 PeriodicWindow（周期开放窗口，只有头文件）。
# 用 localtime_r（POSIX），不限 Linux。
add_library(breeze_time ${TIME_DIR}/time_util.cpp ${TIME_DIR}/now.cpp)
target_compile_options(breeze_time PRIVATE -Wall -Wextra)

# 耗时记录（TimeRecord）：单调时钟的秒表，可选地在析构时写日志。logger 只 PRIVATE：公开头不含它。
add_library(breeze_time_record ${TIME_RECORD_DIR}/time_record.cpp)
target_link_libraries(breeze_time_record PRIVATE breeze_logger)
target_compile_options(breeze_time_record PRIVATE -Wall -Wextra)

# 分层时间轮（TimerWheel）：只依赖标准库，不限平台。
add_library(breeze_timer ${TIMER_DIR}/timer_wheel.cpp)
target_compile_options(breeze_timer PRIVATE -Wall -Wextra)

# 容器：FlatHashMap / FlatHashSet（Swiss table）、LinkedHashMap / LinkedHashSet（保持插入顺序）。只有头文件，只依赖标准库。
add_library(breeze_container INTERFACE)

# 消息统计（MessageStats）：按 id / 名字统计条数与字节，周期写日志。非线程安全。
# 公开头含 flat_hash_map.h，所以 breeze_container 是 PUBLIC；logger 只 PRIVATE：公开头不含它。
add_library(breeze_metrics ${METRICS_DIR}/message_stats.cpp)
target_link_libraries(breeze_metrics PUBLIC breeze_container PRIVATE breeze_logger)
target_compile_options(breeze_metrics PRIVATE -Wall -Wextra)

# 稳定的字节哈希（MurmurHash64A）：只有头文件，只依赖标准库，不限平台。
add_library(breeze_hash INTERFACE)

# 有限状态机（fsm::Machine）：只有头文件，只依赖标准库（用 cxxabi 给状态名 demangle），不限平台。
add_library(breeze_fsm INTERFACE)

# URI 解析（RFC 3986）与百分号编解码：只依赖标准库，不限平台。
add_library(breeze_uri ${URI_DIR}/uri.cpp)
target_compile_options(breeze_uri PRIVATE -Wall -Wextra)

# 弱类型值（VarType）：字符串存放、按需转数字 / 布尔。只有头文件，依赖 breeze_string 的严格数字解析；
# 头里有 fmt::formatter 特化，所以 fmt 也经 INTERFACE 传出去。
add_library(breeze_vartype INTERFACE)
target_link_libraries(breeze_vartype INTERFACE breeze_string fmt::fmt)

# 字符串工具（Split / Join / Trim / 数字解析……）：只依赖标准库，不限平台。
add_library(breeze_string ${STRING_DIR}/string_util.cpp)
target_compile_options(breeze_string PRIVATE -Wall -Wextra)

# 伪随机数（xoshiro256**）：getrandom 取熵、pthread_atfork 让 fork 后重新播种，只支持 Linux，与网络库同一个开关。
if(BREEZE_BUILD_NET)
  add_library(breeze_random ${RANDOM_DIR}/random_util.cpp)
  target_compile_options(breeze_random PRIVATE -Wall -Wextra)
endif()

# 调用栈文本化（Backtrace）：libgcc 的 _Unwind_Backtrace + dladdr，只支持 Linux，所以与网络库同一个开关。
# 不依赖日志。dladdr 在较老的 glibc 里要 -ldl，所以 CMAKE_DL_LIBS 是 PUBLIC。
if(BREEZE_BUILD_NET)
  add_library(breeze_backtrace ${BACKTRACE_DIR}/backtrace.cpp)
  target_link_libraries(breeze_backtrace PUBLIC ${CMAKE_DL_LIBS})
  target_compile_options(breeze_backtrace PRIVATE -Wall -Wextra)
endif()

# 防御式断言（ASSERT_*）。失败时用 breeze_backtrace 留调用栈，经默认 logger 输出，所以两者都是 PRIVATE：公开头不含它们。
# 断言库自己不分 Debug / Release：模式由使用方翻译单元的 NDEBUG（或 BREEZE_ASSERT_FATAL）在宏展开时决定。
if(BREEZE_BUILD_NET)
  add_library(breeze_assert ${ASSERT_DIR}/assert_macros.cpp)
  target_link_libraries(breeze_assert PRIVATE breeze_backtrace breeze_logger)
  target_compile_options(breeze_assert PRIVATE -Wall -Wextra)
  breeze_apply_log_level(breeze_assert)

  # 事件总线：只有头文件。递归发布超限用 ASSERT_RET_VOID 处理，所以依赖 breeze_assert（仅 Linux）。
  add_library(breeze_event INTERFACE)
  target_link_libraries(breeze_event INTERFACE breeze_assert)
endif()

# Lua 5.5 绑定库：小型编译库 + 头文件模板。自带断言/日志，不依赖 breeze_assert，
# 因此不受 BREEZE_BUILD_NET 限制；只依赖 vcpkg 的 lua、fmt 和标准库。
add_library(breeze_lua_binding
  ${BREEZE_LUA_BINDING_DIR}/check.cpp
  ${BREEZE_LUA_BINDING_DIR}/error.cpp
  ${BREEZE_LUA_BINDING_DIR}/lua_state.cpp
  ${BREEZE_LUA_BINDING_DIR}/class.cpp
  ${BREEZE_LUA_BINDING_DIR}/sandbox.cpp)
target_include_directories(breeze_lua_binding PUBLIC ${LUA_INCLUDE_DIR})
target_link_libraries(breeze_lua_binding PUBLIC ${LUA_LIBRARIES} fmt::fmt)
target_compile_features(breeze_lua_binding PUBLIC cxx_std_26)  # 公开头要求 C++26，与仓库全局标准一致
target_compile_options(breeze_lua_binding PRIVATE -Wall -Wextra)

# 可选扩展：table / string / os 工具。
add_library(breeze_lua_binding_ext
  ${BREEZE_LUA_BINDING_DIR}/ext/ext.cpp
  ${BREEZE_LUA_BINDING_DIR}/ext/table_ext.cpp
  ${BREEZE_LUA_BINDING_DIR}/ext/string_ext.cpp
  ${BREEZE_LUA_BINDING_DIR}/ext/os_ext.cpp)
target_link_libraries(breeze_lua_binding_ext PUBLIC breeze_lua_binding)
target_compile_options(breeze_lua_binding_ext PRIVATE -Wall -Wextra)

# Lua 侧的 protobuf 编解码（base/lua_pb）：只支持 proto3 与 Lua 5.5.1，编解码核心不依赖 Lua，
# 绑定（codec / require("pb")）在 P3 接上。设计见 docs/Lua_pb库设计.md。
# 描述符由构建期 protoc 产出（breeze_proto_descriptor），库本身不读文件系统。
add_library(breeze_lua_pb ${BREEZE_LUA_PB_DIR}/schema.cpp ${BREEZE_LUA_PB_DIR}/codec.cpp ${BREEZE_LUA_PB_DIR}/lua_pb.cpp)
target_link_libraries(breeze_lua_pb PUBLIC breeze_lua_binding)
target_compile_options(breeze_lua_pb PRIVATE -Wall -Wextra)

# 测试用的三份描述符：主 schema、第二个文件（测拼接与去重）、只有 proto2 的（测拒绝）。
set(LUA_PB_TEST_PB_DIR ${CMAKE_CURRENT_BINARY_DIR}/lua_pb_proto)
breeze_proto_descriptor(lua_pb_test_descriptor
  PROTO_DIR ${BREEZE_LUA_PB_DIR}/testdata OUT_DIR ${LUA_PB_TEST_PB_DIR} NAME lua_pb_test.pb)
breeze_proto_descriptor(lua_pb_extra_descriptor
  PROTO_DIR ${BREEZE_LUA_PB_DIR}/testdata/extra OUT_DIR ${LUA_PB_TEST_PB_DIR} NAME lua_pb_extra.pb)
breeze_proto_descriptor(lua_pb_reject_descriptor
  PROTO_DIR ${BREEZE_LUA_PB_DIR}/testdata/reject OUT_DIR ${LUA_PB_TEST_PB_DIR} NAME lua_pb_reject.pb)

add_executable(lua_pb_wire_test ${BREEZE_LUA_PB_DIR}/lua_pb_wire_test.cpp)
target_link_libraries(lua_pb_wire_test PRIVATE breeze_lua_pb)
target_compile_options(lua_pb_wire_test PRIVATE -Wall -Wextra)
add_test(NAME lua_pb_wire_test COMMAND lua_pb_wire_test)

# 没有 protoc 时不建描述符目标，schema 测试也一并跳过（wire 测试不受影响）。
if(TARGET lua_pb_test_descriptor)
  add_executable(lua_pb_schema_test ${BREEZE_LUA_PB_DIR}/lua_pb_schema_test.cpp)
  target_link_libraries(lua_pb_schema_test PRIVATE breeze_lua_pb)
  target_compile_options(lua_pb_schema_test PRIVATE -Wall -Wextra)
  target_compile_definitions(lua_pb_schema_test PRIVATE
    LUA_PB_TEST_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_test.pb"
    LUA_PB_TEST_EXTRA_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_extra.pb"
    LUA_PB_TEST_REJECT_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_reject.pb")
  add_dependencies(lua_pb_schema_test lua_pb_test_descriptor lua_pb_extra_descriptor lua_pb_reject_descriptor)
  add_test(NAME lua_pb_schema_test COMMAND lua_pb_schema_test)

  # 同一份源码在 -fno-exceptions 下再编一遍：守住"核心不依赖异常"。
  add_executable(lua_pb_noexc_test ${BREEZE_LUA_PB_DIR}/lua_pb_schema_test.cpp)
  target_link_libraries(lua_pb_noexc_test PRIVATE breeze_lua_pb)
  target_compile_options(lua_pb_noexc_test PRIVATE -Wall -Wextra -fno-exceptions)
  target_compile_definitions(lua_pb_noexc_test PRIVATE
    LUA_PB_TEST_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_test.pb"
    LUA_PB_TEST_EXTRA_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_extra.pb"
    LUA_PB_TEST_REJECT_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_reject.pb")
  add_dependencies(lua_pb_noexc_test lua_pb_test_descriptor lua_pb_extra_descriptor lua_pb_reject_descriptor)
  add_test(NAME lua_pb_noexc_test COMMAND lua_pb_noexc_test)

  # codec：真的起 lua_State（Lua 由 breeze_lua_binding 带进来）
  foreach(_t lua_pb_codec_test lua_pb_hostile_test)
    add_executable(${_t} ${BREEZE_LUA_PB_DIR}/${_t}.cpp)
    target_link_libraries(${_t} PRIVATE breeze_lua_pb)
    target_compile_options(${_t} PRIVATE -Wall -Wextra)
    target_compile_definitions(${_t} PRIVATE
      LUA_PB_TEST_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_test.pb")
    add_dependencies(${_t} lua_pb_test_descriptor)
    add_test(NAME ${_t} COMMAND ${_t})
  endforeach()

  # 绑定层：require("pb") + pb.encode / pb.decode。
  # 测试里的多线程冒烟（各线程自己的 lua_State，共享 Schema）默认开启；tsan 预设下会顺带查数据竞争。
  function(lua_pb_configure_binding_test t)
    target_link_libraries(${t} PRIVATE breeze_lua_pb Threads::Threads)
    target_compile_definitions(${t} PRIVATE LUA_PB_TEST_ENABLE_THREADS)
  endfunction()

  add_executable(lua_pb_binding_test ${BREEZE_LUA_PB_DIR}/lua_pb_binding_test.cpp)
  lua_pb_configure_binding_test(lua_pb_binding_test)
  target_compile_options(lua_pb_binding_test PRIVATE -Wall -Wextra)
  target_compile_definitions(lua_pb_binding_test PRIVATE
    LUA_PB_TEST_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_test.pb")
  add_dependencies(lua_pb_binding_test lua_pb_test_descriptor)
  add_test(NAME lua_pb_binding_test COMMAND lua_pb_binding_test)

  # 同一份绑定测试在 -fno-exceptions 下再编一遍：绑定层同样不许依赖异常。
  add_executable(lua_pb_binding_noexc_test ${BREEZE_LUA_PB_DIR}/lua_pb_binding_test.cpp)
  lua_pb_configure_binding_test(lua_pb_binding_noexc_test)
  target_compile_options(lua_pb_binding_noexc_test PRIVATE -Wall -Wextra -fno-exceptions)
  target_compile_definitions(lua_pb_binding_noexc_test PRIVATE
    LUA_PB_TEST_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_test.pb")
  add_dependencies(lua_pb_binding_noexc_test lua_pb_test_descriptor)
  add_test(NAME lua_pb_binding_noexc_test COMMAND lua_pb_binding_noexc_test)
endif()

# 测试与 breeze 其余库一致：本地 CHECK + add_test，不引测试框架。
foreach(_t lua_core_test lua_check_test lua_class_test lua_sandbox_test
          lua_coroutine_test)
  add_executable(${_t} ${BREEZE_LUA_BINDING_DIR}/${_t}.cpp)
  target_link_libraries(${_t} PRIVATE breeze_lua_binding)
  target_compile_options(${_t} PRIVATE -Wall -Wextra)
  add_test(NAME ${_t} COMMAND ${_t})
endforeach()

# 同一份测试源码在 -fno-exceptions 下再编一遍：守住“核心不依赖异常”。
add_executable(lua_core_noexc_test ${BREEZE_LUA_BINDING_DIR}/lua_core_test.cpp)
target_link_libraries(lua_core_noexc_test PRIVATE breeze_lua_binding)
target_compile_options(lua_core_noexc_test PRIVATE -Wall -Wextra -fno-exceptions)
add_test(NAME lua_core_noexc_test COMMAND lua_core_noexc_test)

add_executable(lua_ext_test ${BREEZE_LUA_BINDING_DIR}/lua_ext_test.cpp)
target_link_libraries(lua_ext_test PRIVATE breeze_lua_binding_ext)
target_compile_options(lua_ext_test PRIVATE -Wall -Wextra)
add_test(NAME lua_ext_test COMMAND lua_ext_test)

# 测试构建链接的是带 LUA_USE_APICHECK 的 Lua（debug/asan 预设经 vcpkg overlay 打开）。
# 自检程序故意误用 C API，WILL_FAIL 期待它 abort，以此证明开关真的生效。
option(BREEZE_LUA_APICHECK "breeze::lua_binding tests link a LUA_USE_APICHECK build" OFF)
if(BREEZE_LUA_APICHECK)
  add_executable(lua_apicheck_selftest ${BREEZE_LUA_BINDING_DIR}/lua_apicheck_selftest.cpp)
  target_link_libraries(lua_apicheck_selftest PRIVATE breeze_lua_binding)
  target_compile_options(lua_apicheck_selftest PRIVATE -Wall -Wextra)
  add_test(NAME lua_apicheck_selftest COMMAND lua_apicheck_selftest)
endif()

if(BREEZE_BUILD_NET)
  # 线程基础库：Thread（创建失败返回 errno、不抛异常）、this_thread（缓存 tid / 线程名 / 是否主线程）、WaitGroup、SpinLock、
  # ThreadPool。用到 pthread 命名、亲和性与 gettid，只支持 Linux，所以与网络库同一个开关。
  # breeze_logger 只 PRIVATE：thread.cpp 等用日志报编程错误，使用方看不到这个依赖。
  add_library(breeze_thread
    ${THREAD_DIR}/thread.cpp
    ${THREAD_DIR}/current_thread.cpp
    ${THREAD_DIR}/wait_group.cpp
    ${THREAD_DIR}/thread_pool.cpp)
  target_link_libraries(breeze_thread PUBLIC Threads::Threads PRIVATE breeze_logger)
  target_compile_options(breeze_thread PRIVATE -Wall -Wextra)
  breeze_apply_log_level(breeze_thread)

  # 共享内存通道的底座（Sidecar 的同机通道，设计见 docs/共享内存IPC设计.md）：memfd 封印、镜像映射、SPSC 字节环、唤醒协议。
  # 纯数据结构，不依赖 EventLoop 与网络，不写日志，错误以 errno / 状态码返回。用 memfd_create / eventfd，只支持 Linux。
  # breeze_time 只 PRIVATE：时钟读数在 shm_ring.cpp 里，公开头不含它。
  add_library(breeze_shm
    ${SHM_DIR}/shm_defs.cpp
    ${SHM_DIR}/shm_memfd.cpp
    ${SHM_DIR}/shm_mirror_map.cpp
    ${SHM_DIR}/shm_ring.cpp
    ${SHM_DIR}/shm_channel.cpp)
  target_link_libraries(breeze_shm PRIVATE breeze_time)
  target_compile_options(breeze_shm PRIVATE -Wall -Wextra)

  # 日志只 PRIVATE 链接，使用方看不到这个依赖。
  add_library(breeze_net
    ${NET_DIR}/endpoint/endpoint.cpp
    ${NET_DIR}/codec/length_prefix_codec.cpp
    ${NET_DIR}/ws/ws_codec.cpp
    ${NET_DIR}/ws/internal/http_upgrade.cpp
    ${NET_DIR}/ws/internal/ws_frame.cpp
    ${NET_DIR}/connection/connection_handle.cpp
    ${NET_DIR}/loop/event_loop_group.cpp
    ${NET_DIR}/loop/connection_table.cpp
    ${NET_DIR}/loop/group_registry.cpp
    ${NET_DIR}/loop/event_loop.cpp
    ${NET_DIR}/loop/poller.cpp
    ${NET_DIR}/loop/poller/epoll_poller.cpp
    ${NET_DIR}/loop/poller/poll_poller.cpp
    ${NET_DIR}/socket/unique_fd.cpp
    ${NET_DIR}/socket/socket_address.cpp
    ${NET_DIR}/stream/internal/stream_listener.cpp
    ${NET_DIR}/stream/internal/stream_dialer.cpp
    ${NET_DIR}/stream/internal/stream_socket.cpp
    ${NET_DIR}/stream/internal/stream_socket_config.cpp
    ${NET_DIR}/stream/internal/fd_passing.cpp
    ${NET_DIR}/stream/internal/acceptor.cpp
    ${NET_DIR}/stream/internal/connector.cpp
    ${NET_DIR}/stream/internal/stream_connection.cpp
    ${NET_DIR}/stream/internal/layered_stream_connection.cpp
    ${NET_DIR}/tcp/tcp_socket.cpp
    ${NET_DIR}/tcp/tcp_endpoint.cpp
    ${NET_DIR}/tcp/tcp_server.cpp
    ${NET_DIR}/tcp/tcp_client.cpp
    ${NET_DIR}/uds/uds_socket.cpp
    ${NET_DIR}/uds/uds_endpoint.cpp
    ${NET_DIR}/uds/uds_server.cpp
    ${NET_DIR}/uds/uds_client.cpp
    ${NET_DIR}/kcp/kcp_endpoint.cpp)
  # breeze_queue 是 PUBLIC：event_loop.h 里有 MpscQueue；breeze_buffer 同理：公开头里有 SharedBuffer / Buffer；
  # breeze_thread：event_loop_thread.h 里有 Thread，测试与 bench 要用。
  # breeze_string / breeze_random / breeze_hash：WebSocket 的 UTF-8 / base64 / 掩码键 / SHA-1，不出现在公开头里。
  target_link_libraries(breeze_net PUBLIC Threads::Threads breeze_queue breeze_buffer breeze_thread
                        PRIVATE breeze_logger breeze_string breeze_random breeze_hash)
  target_compile_options(breeze_net PRIVATE -Wall -Wextra)
  breeze_apply_log_level(breeze_net)

  # kcp 单独一个库：KCP 只在这里 PRIVATE 链接，不用 kcp 的使用方（只用 TCP / UDS）不背这个依赖。
  # 端点（KcpEndpoint）仍在 breeze_net：它只是地址类型，NetModule 解析端点字符串要用。
  add_library(breeze_net_kcp
    ${NET_DIR}/kcp/kcp_protocol.cpp
    ${NET_DIR}/kcp/kcp_server.cpp
    ${NET_DIR}/kcp/kcp_client.cpp
    ${NET_DIR}/kcp/internal/ticket_table.cpp
    ${NET_DIR}/kcp/internal/udp_socket.cpp
    ${NET_DIR}/kcp/internal/kcp_session.cpp
    ${NET_DIR}/kcp/internal/kcp_connection.cpp)
  target_link_libraries(breeze_net_kcp PUBLIC breeze_net PRIVATE kcp::kcp breeze_container breeze_logger)
  target_compile_options(breeze_net_kcp PRIVATE -Wall -Wextra)
  breeze_apply_log_level(breeze_net_kcp)

  # TLS（BoringSSL）单独一个库：BoringSSL 只在这里 PRIVATE 链接，不用 TLS 的使用方不背这个依赖；breeze_net 里没有任何 TLS 类型，
  # 它只认 IStreamLayer 接口（stream/stream_layer_interface.h）。公开头（tls_options.h / tls_context.h）也不含 openssl 的头文件。
  # BREEZE_BUILD_NET_TLS=OFF 时整个库与它的测试都不建。BoringSSL 是 vcpkg 的 `tls` feature（默认开）：不要它的构建用
  # `release-notls` 预设（VCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON + BREEZE_BUILD_NET_TLS=OFF），vcpkg 就不会编译 BoringSSL。
  option(BREEZE_BUILD_NET_TLS "构建 breeze_net_tls（BoringSSL 实现的 TLS 层）" ON)
  if(BREEZE_BUILD_NET_TLS)
    find_package(OpenSSL CONFIG QUIET) # vcpkg 的 boringssl 提供 OpenSSL::SSL / OpenSSL::Crypto
    if(NOT TARGET OpenSSL::SSL)
      message(FATAL_ERROR
        "BREEZE_BUILD_NET_TLS=ON 需要 BoringSSL，但没有找到：vcpkg 的 `tls` feature 没装"
        "（用了 -DVCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON？）。要么去掉它，要么改 -DBREEZE_BUILD_NET_TLS=OFF（release-notls 预设）。")
    endif()
    add_library(breeze_net_tls
      ${NET_DIR}/tls/tls_context.cpp
      ${NET_DIR}/tls/internal/tls_layer.cpp
      ${NET_DIR}/tls/internal/tls_bio.cpp)
    target_link_libraries(breeze_net_tls PUBLIC breeze_net PRIVATE OpenSSL::SSL OpenSSL::Crypto breeze_logger)
    target_compile_options(breeze_net_tls PRIVATE -Wall -Wextra)
    breeze_apply_log_level(breeze_net_tls)
  endif()

  # 共享内存通道的握手与服务端 / 客户端（base/shm 的网络一侧，放在 agent/shm/，设计见 docs/共享内存IPC设计.md §6.1）：
  # 单独一个库，不用共享内存的使用方（只用 TCP / UDS）不背这个依赖。
  # UDS 传 fd 的封装（stream/internal/fd_passing）是通用的，在 breeze_net 里。
  add_library(breeze_net_shm
    ${NET_DIR}/agent/shm/shm_protocol.cpp
    ${NET_DIR}/agent/shm/shm_channel_server.cpp
    ${NET_DIR}/agent/shm/shm_channel_client.cpp)
  target_link_libraries(breeze_net_shm PUBLIC breeze_net breeze_shm PRIVATE breeze_logger)
  target_compile_options(breeze_net_shm PRIVATE -Wall -Wextra)
  breeze_apply_log_level(breeze_net_shm)

  # Agent 的消息信封、路由表与路由器（设计见 docs/共享内存IPC设计.md §4 / §10）。
  # 传输层（握手、ShmChannelServer / ShmChannelClient）在同目录的 shm/ 下，单独编成 breeze_net_shm。
  add_library(breeze_net_agent
    ${NET_DIR}/agent/envelope.cpp
    ${NET_DIR}/agent/route_table.cpp
    ${NET_DIR}/agent/agent_router.cpp
    ${NET_DIR}/agent/shm_connection.cpp
    ${NET_DIR}/agent/agent_client.cpp
    ${NET_DIR}/agent/agent_server.cpp)
  # breeze_time 只 PRIVATE：时钟读数在 agent_router.cpp 里（与共享内存环盖入队时刻用同一个时钟）。
  target_link_libraries(breeze_net_agent PUBLIC breeze_net_shm PRIVATE breeze_logger breeze_time)
  target_compile_options(breeze_net_agent PRIVATE -Wall -Wextra)
  breeze_apply_log_level(breeze_net_agent)
endif()

add_library(breeze_app
  ${APP_DIR}/app.cpp
  ${APP_DIR}/lifecycle.cpp
  ${APP_DIR}/loop.cpp)
target_link_libraries(breeze_app PUBLIC Threads::Threads PRIVATE breeze_logger)
target_compile_options(breeze_app PRIVATE -Wall -Wextra)
breeze_apply_log_level(breeze_app)

enable_testing()
add_executable(app_test ${APP_DIR}/app_test.cpp)
target_link_libraries(app_test PRIVATE breeze_app breeze_logger)
add_test(NAME app_test COMMAND app_test)

add_executable(args_test ${ARGS_DIR}/args_test.cpp)
target_link_libraries(args_test PRIVATE breeze_args)
add_test(NAME args_test COMMAND args_test)

# 测试要直接喂 HourlyFileSink（base/logger/internal/），所以也直接链接 spdlog，使用方则不行。
add_executable(logger_test ${LOGGER_DIR}/logger_test.cpp)
target_link_libraries(logger_test PRIVATE breeze_logger spdlog::spdlog)
add_test(NAME logger_test COMMAND logger_test)

# 真实的 schema（config/schema/）：生成并编译，schema 改坏了构建就失败。
breeze_config_schema(breeze_config_schemas SCHEMA_DIR ${CONFIG_SCHEMA_ROOT} GEN_SUBDIR config)

# 内核模块：依赖 App（Module 基类）与 Logger；LoggerConfig 出现在 LogModule 的构造函数里，故 PUBLIC。
# ConfigModule 的头文件里有 ArgsParser 与生成的 CommonConfig，所以 breeze_args / breeze_config_schemas 也是 PUBLIC。
add_library(breeze_kernel ${KERNEL_DIR}/log_module.cpp ${KERNEL_DIR}/config_module.cpp)
# log_config_yaml.h 同时用到 Logger 与 Config 的类型，所以两者都是 PUBLIC。
target_link_libraries(breeze_kernel PUBLIC breeze_app breeze_logger breeze_config breeze_args breeze_config_schemas)
target_compile_options(breeze_kernel PRIVATE -Wall -Wextra)
breeze_apply_log_level(breeze_kernel)

# framework/net：把 base/net 的连接事件回投 App 主循环（MainLoopExecutor）并装配成模块（NetModule）。
# net.proto 生成的头文件经 breeze_config_schemas 传递。网络库只支持 Linux。
if(BREEZE_BUILD_NET)
  # tls:// / wss:// 的上下文经**链接期选择**：ON 时链真正调 breeze_net_tls 的那份，OFF 时链桩（明确报错、不退化成明文）。
  # breeze_net_module 自己不含任何 TLS 类型（见 framework/net/net_module_tls.h）。
  if(BREEZE_BUILD_NET_TLS)
    set(NET_MODULE_TLS_SRC ${NET_MODULE_DIR}/net_module_tls.cpp)
  else()
    set(NET_MODULE_TLS_SRC ${NET_MODULE_DIR}/net_module_tls_stub.cpp)
  endif()
  add_library(breeze_net_module ${NET_MODULE_DIR}/main_loop_executor.cpp ${NET_MODULE_DIR}/net_module.cpp ${NET_MODULE_TLS_SRC})
  target_link_libraries(breeze_net_module PUBLIC breeze_net breeze_net_kcp breeze_net_agent breeze_kernel breeze_queue
                        breeze_config_schemas)
  if(BREEZE_BUILD_NET_TLS)
    # PUBLIC：net_module 的测试与使用方经它间接用到 TlsContext 的符号（静态库不传递链接就需要每个使用方自己链）。
    target_link_libraries(breeze_net_module PUBLIC breeze_net_tls)
  endif()
  target_compile_options(breeze_net_module PRIVATE -Wall -Wextra)
  breeze_apply_log_level(breeze_net_module)
endif()

add_executable(log_module_test ${KERNEL_DIR}/log_module_test.cpp)
target_link_libraries(log_module_test PRIVATE breeze_kernel)
add_test(NAME log_module_test COMMAND log_module_test)

add_executable(config_module_test ${KERNEL_DIR}/config_module_test.cpp)
target_link_libraries(config_module_test PRIVATE breeze_kernel)
target_compile_definitions(config_module_test PRIVATE BREEZE_CONFIG_DIR="${CONFIG_SCHEMA_ROOT}/..")
add_test(NAME config_module_test COMMAND config_module_test)

# 编译期剥离本身的测试：该 TU 自己定义 BREEZE_LOG_ACTIVE_LEVEL，与构建类型无关。
add_executable(logger_strip_test ${LOGGER_DIR}/logger_strip_test.cpp)
target_link_libraries(logger_strip_test PRIVATE breeze_logger)
add_test(NAME logger_strip_test COMMAND logger_strip_test)

# 鲁棒性（队列溢出、多后台线程、多线程压力、Shutdown 并发、滚动并发）与时区/夏令时。
# 都要直接用 internal/ 里的 sink 和测试工具，所以与 logger_test 一样直接链接 spdlog。
add_executable(logger_robust_test ${LOGGER_DIR}/logger_robust_test.cpp)
target_link_libraries(logger_robust_test PRIVATE breeze_logger spdlog::spdlog Threads::Threads)
add_test(NAME logger_robust_test COMMAND logger_robust_test)

# TZ 环境变量只能在没有其它线程时改，所以单独一个进程。
add_executable(logger_tz_test ${LOGGER_DIR}/logger_tz_test.cpp)
target_link_libraries(logger_tz_test PRIVATE breeze_logger spdlog::spdlog)
add_test(NAME logger_tz_test COMMAND logger_tz_test)

add_executable(config_test ${CONFIG_DIR}/config_test.cpp)
target_link_libraries(config_test PRIVATE breeze_config)
add_test(NAME config_test COMMAND config_test)

add_executable(log_config_yaml_test ${KERNEL_DIR}/log_config_yaml_test.cpp)
target_link_libraries(log_config_yaml_test PRIVATE breeze_kernel)
add_test(NAME log_config_yaml_test COMMAND log_config_yaml_test)

# 生成器自己的测试。样例 schema 覆盖全部特性。
#   configgen_cpp_test：schema → 生成的头文件 → base/config 运行时，端到端
#   configgen_py_test ：schema 校验、确定性输出、JSON Schema，以及生成的 Go 代码能 vet / 跑通（需要 protoc）
breeze_config_schema(configgen_sample SCHEMA_DIR ${CONFIGGEN_DIR}/testdata/schema)
add_executable(configgen_cpp_test ${CONFIGGEN_DIR}/testdata/configgen_cpp_test.cpp)
target_link_libraries(configgen_cpp_test PRIVATE configgen_sample)
add_test(NAME configgen_cpp_test COMMAND configgen_cpp_test)

add_test(NAME configgen_py_test
  COMMAND Python3::Interpreter -m unittest test_configgen -v
  WORKING_DIRECTORY ${CONFIGGEN_DIR})

# include 约定（设计 §4.13）：base/ 不能依赖 framework/；外部代码只 include net 的公开头（测试与 bench 不受限）。
# 整个 src/cpp 是 include 根，目录不拦，靠这个脚本守。
add_test(NAME includes_test
  COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/../../tools/check_includes.py ${CMAKE_SOURCE_DIR})

# 网络库分层：epoll / poll 的头、位、系统调用只准出现在各自后端目录，协议核心与 loop 不直接收发（脚本头注释有规则与例外）。
# 先跑自检，确认规则本身没有悄悄失效；再扫生产源码。
add_test(NAME net_layering_selftest
  COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/../../tools/check_net_layering.py --selftest)
add_test(NAME net_layering_test
  COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/../../tools/check_net_layering.py ${CMAKE_SOURCE_DIR})

add_executable(common_config_test ${KERNEL_DIR}/common_config_test.cpp)
target_link_libraries(common_config_test PRIVATE breeze_config_schemas)
# 测试读仓库里真实的 config/common.yaml 与 config/env/*.yaml
target_compile_definitions(common_config_test PRIVATE BREEZE_CONFIG_DIR="${CONFIG_SCHEMA_ROOT}/..")
add_test(NAME common_config_test COMMAND common_config_test)

# 队列只有头文件，测试 TU 就是编译它们的地方，所以这里开 -Wall -Wextra。
add_executable(queue_test ${QUEUE_DIR}/queue_test.cpp)
target_link_libraries(queue_test PRIVATE breeze_queue)
target_compile_options(queue_test PRIVATE -Wall -Wextra)
add_test(NAME queue_test COMMAND queue_test)
set_tests_properties(queue_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")

# 头文件库，测试 TU 就是编译它们的地方，所以这里开 -Wall -Wextra。singleton_test 要 fork，只在 Linux 上构建。
add_executable(defer_test ${DEFER_DIR}/defer_test.cpp)
target_link_libraries(defer_test PRIVATE breeze_defer)
target_compile_options(defer_test PRIVATE -Wall -Wextra)
add_test(NAME defer_test COMMAND defer_test)

add_executable(noncopyable_test ${NONCOPYABLE_DIR}/noncopyable_test.cpp)
target_link_libraries(noncopyable_test PRIVATE breeze_noncopyable)
target_compile_options(noncopyable_test PRIVATE -Wall -Wextra)
add_test(NAME noncopyable_test COMMAND noncopyable_test)

if(BREEZE_BUILD_NET)
  add_executable(random_util_test ${RANDOM_DIR}/random_util_test.cpp)
  target_link_libraries(random_util_test PRIVATE breeze_random Threads::Threads)
  target_compile_options(random_util_test PRIVATE -Wall -Wextra)
  add_test(NAME random_util_test COMMAND random_util_test)
  set_tests_properties(random_util_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")

  add_executable(singleton_test ${SINGLETON_DIR}/singleton_test.cpp)
  target_link_libraries(singleton_test PRIVATE breeze_singleton Threads::Threads)
  target_compile_options(singleton_test PRIVATE -Wall -Wextra)
  add_test(NAME singleton_test COMMAND singleton_test)
  set_tests_properties(singleton_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")
endif()

# 两个测试都会改 TZ 环境变量（setenv + tzset），所以各自独立成进程，且用例里不起会读时区的线程。
foreach(t time_util_test now_test)
  add_executable(${t} ${TIME_DIR}/${t}.cpp)
  target_link_libraries(${t} PRIVATE breeze_time)
  target_compile_options(${t} PRIVATE -Wall -Wextra)
  add_test(NAME ${t} COMMAND ${t})
  set_tests_properties(${t} PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")
endforeach()

# 与 Now 配合的用例会冻结 / 偏移 Now（进程级状态），所以独立成进程。
add_executable(periodic_window_test ${TIME_DIR}/periodic_window_test.cpp)
target_link_libraries(periodic_window_test PRIVATE breeze_time)
target_compile_options(periodic_window_test PRIVATE -Wall -Wextra)
add_test(NAME periodic_window_test COMMAND periodic_window_test)
set_tests_properties(periodic_window_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")

add_executable(time_record_test ${TIME_RECORD_DIR}/time_record_test.cpp)
target_link_libraries(time_record_test PRIVATE breeze_time_record)
target_compile_options(time_record_test PRIVATE -Wall -Wextra)
add_test(NAME time_record_test COMMAND time_record_test)

add_executable(message_stats_test ${METRICS_DIR}/message_stats_test.cpp)
target_link_libraries(message_stats_test PRIVATE breeze_metrics)
target_compile_options(message_stats_test PRIVATE -Wall -Wextra)
add_test(NAME message_stats_test COMMAND message_stats_test)

foreach(t timer_wheel_test timer_wheel_model_test)
  add_executable(${t} ${TIMER_DIR}/${t}.cpp)
  target_link_libraries(${t} PRIVATE breeze_timer)
  target_compile_options(${t} PRIVATE -Wall -Wextra)
  add_test(NAME ${t} COMMAND ${t})
endforeach()

# flat_hash_test 用 fork 测 at() 找不到键会 abort，所以只在 Linux 上构建。同一份源码再编一份强制 SWAR 的版本：
# x86 上平时走 SSE2，没有 SSE2 的平台（如 aarch64）走 SWAR，两条路径都要测。
if(BREEZE_BUILD_NET)
  add_executable(flat_hash_test ${CONTAINER_DIR}/flat_hash_test.cpp)
  target_link_libraries(flat_hash_test PRIVATE breeze_container)
  target_compile_options(flat_hash_test PRIVATE -Wall -Wextra)
  add_test(NAME flat_hash_test COMMAND flat_hash_test)

  add_executable(flat_hash_swar_test ${CONTAINER_DIR}/flat_hash_test.cpp)
  target_link_libraries(flat_hash_swar_test PRIVATE breeze_container)
  target_compile_options(flat_hash_swar_test PRIVATE -Wall -Wextra)
  target_compile_definitions(flat_hash_swar_test PRIVATE BREEZE_CONTAINER_FORCE_SWAR=1 BREEZE_EXPECT_GROUP_WIDTH=8)
  add_test(NAME flat_hash_swar_test COMMAND flat_hash_swar_test)

  add_executable(event_bus_test ${EVENT_DIR}/event_bus_test.cpp)
  target_link_libraries(event_bus_test PRIVATE breeze_event)
  target_compile_options(event_bus_test PRIVATE -Wall -Wextra)
  add_test(NAME event_bus_test COMMAND event_bus_test)
  set_tests_properties(event_bus_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")

  add_executable(linked_hash_test ${CONTAINER_DIR}/linked_hash_test.cpp)
  target_link_libraries(linked_hash_test PRIVATE breeze_container)
  target_compile_options(linked_hash_test PRIVATE -Wall -Wextra)
  add_test(NAME linked_hash_test COMMAND linked_hash_test)
endif()

add_executable(murmur_hash_test ${HASH_DIR}/murmur_hash_test.cpp)
target_link_libraries(murmur_hash_test PRIVATE breeze_hash)
target_compile_options(murmur_hash_test PRIVATE -Wall -Wextra)
add_test(NAME murmur_hash_test COMMAND murmur_hash_test)

add_executable(fsm_test ${FSM_DIR}/fsm_test.cpp)
target_link_libraries(fsm_test PRIVATE breeze_fsm)
target_compile_options(fsm_test PRIVATE -Wall -Wextra)
add_test(NAME fsm_test COMMAND fsm_test)

add_executable(var_type_test ${VARTYPE_DIR}/var_type_test.cpp)
target_link_libraries(var_type_test PRIVATE breeze_vartype)
target_compile_options(var_type_test PRIVATE -Wall -Wextra)
add_test(NAME var_type_test COMMAND var_type_test)
set_tests_properties(var_type_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")

add_executable(uri_test ${URI_DIR}/uri_test.cpp)
target_link_libraries(uri_test PRIVATE breeze_uri)
target_compile_options(uri_test PRIVATE -Wall -Wextra)
add_test(NAME uri_test COMMAND uri_test)
set_tests_properties(uri_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")

add_executable(string_util_test ${STRING_DIR}/string_util_test.cpp)
target_link_libraries(string_util_test PRIVATE breeze_string)
target_compile_options(string_util_test PRIVATE -Wall -Wextra)
add_test(NAME string_util_test COMMAND string_util_test)

add_executable(utf8_test ${STRING_DIR}/utf8_test.cpp)
target_link_libraries(utf8_test PRIVATE breeze_string)
target_compile_options(utf8_test PRIVATE -Wall -Wextra)
add_test(NAME utf8_test COMMAND utf8_test)

add_executable(sha1_test ${HASH_DIR}/sha1_test.cpp)
target_link_libraries(sha1_test PRIVATE breeze_hash)
target_compile_options(sha1_test PRIVATE -Wall -Wextra)
add_test(NAME sha1_test COMMAND sha1_test)

# base64 的测试里用 SHA-1 复算 RFC 6455 的握手例子，所以多链 breeze_hash。
add_executable(base64_test ${STRING_DIR}/base64_test.cpp)
target_link_libraries(base64_test PRIVATE breeze_string breeze_hash)
target_compile_options(base64_test PRIVATE -Wall -Wextra)
add_test(NAME base64_test COMMAND base64_test)

add_executable(buffer_test ${BUFFER_DIR}/buffer_test.cpp)
target_link_libraries(buffer_test PRIVATE breeze_buffer)
target_compile_options(buffer_test PRIVATE -Wall -Wextra)
add_test(NAME buffer_test COMMAND buffer_test)

add_executable(shared_buffer_test ${BUFFER_DIR}/shared_buffer_test.cpp)
target_link_libraries(shared_buffer_test PRIVATE breeze_buffer Threads::Threads)
target_compile_options(shared_buffer_test PRIVATE -Wall -Wextra)
add_test(NAME shared_buffer_test COMMAND shared_buffer_test)

if(BREEZE_BUILD_NET)
  # breeze_net_test(<名> [DIR <子目录>] [LIB <库>])：${NET_DIR}/[<子目录>/]<名>.cpp 编成同名测试，
  # 测试放在被测代码所在的目录，跨组件的集成测试放 testing/。
  # LIB = 链接的库（默认 breeze_net，kcp 的测试用 breeze_net_kcp）。
  # 测试公共件（base/net/testing/net_test_util.h）与别的头一样从 src/cpp 起算 include。
  # 每个测试另有一个 <名>_poll 变体（标签 poll）：同一个可执行文件，环境变量 BREEZE_NET_TEST_POLLER=poll 把默认后端
  # 换成 PollPoller（testing/test_poller_env.cpp 在 main 之前读它）。NO_POLL = 不要 poll 变体（测试本身就直接指定 Poller）。
  function(breeze_net_test name)
    cmake_parse_arguments(A "NO_POLL" "DIR;LIB" "" ${ARGN})
    if(A_DIR)
      add_executable(${name} ${NET_DIR}/${A_DIR}/${name}.cpp ${NET_DIR}/testing/test_poller_env.cpp)
    else()
      add_executable(${name} ${NET_DIR}/${name}.cpp ${NET_DIR}/testing/test_poller_env.cpp)
    endif()
    if(A_LIB)
      target_link_libraries(${name} PRIVATE ${A_LIB})
    else()
      target_link_libraries(${name} PRIVATE breeze_net)
    endif()
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    add_test(NAME ${name} COMMAND ${name})
    # EventLoop 的任务队列用 moodycamel：tsan 下要带压制清单（原因见 tsan.supp）；其它预设下为空。
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")
    if(NOT A_NO_POLL)
      add_test(NAME ${name}_poll COMMAND ${name})
      set_tests_properties(${name}_poll PROPERTIES ENVIRONMENT "BREEZE_NET_TEST_POLLER=poll;${BREEZE_TEST_ENV}" LABELS poll)
    endif()
  endfunction()

  # base/thread 的测试：只依赖 breeze_thread。
  function(breeze_thread_test name)
    add_executable(${name} ${THREAD_DIR}/${name}.cpp)
    target_link_libraries(${name} PRIVATE breeze_thread)
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")
  endfunction()

  breeze_thread_test(thread_test)
  breeze_thread_test(current_thread_test)
  breeze_thread_test(spin_lock_test)
  breeze_thread_test(wait_group_test)
  breeze_thread_test(thread_pool_test)

  # base/shm 的测试：只依赖 breeze_shm。多进程用例用 fork；tsan 没有在本机跑过（设计文档 §12），真机上要补。
  function(breeze_shm_test name)
    add_executable(${name} ${SHM_DIR}/${name}.cpp)
    target_link_libraries(${name} PRIVATE breeze_shm Threads::Threads)
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}" TIMEOUT 240)
  endfunction()

  breeze_shm_test(shm_layout_test)
  breeze_shm_test(shm_ring_test)
  breeze_shm_test(shm_untrusted_test)
  breeze_shm_test(shm_multiprocess_test)

  # base/backtrace 与 base/assert 的测试。符号名要 -rdynamic（ENABLE_EXPORTS），否则 dladdr 看不到可执行文件自己的函数。
  # logger 是 breeze_assert 的 PRIVATE 依赖，测试要读日志写到 stderr 的内容，不需要直接链它。
  add_executable(backtrace_test ${BACKTRACE_DIR}/backtrace_test.cpp)
  target_link_libraries(backtrace_test PRIVATE breeze_backtrace)
  set_target_properties(backtrace_test PROPERTIES ENABLE_EXPORTS ON)
  target_compile_options(backtrace_test PRIVATE -Wall -Wextra)
  add_test(NAME backtrace_test COMMAND backtrace_test)
  set_tests_properties(backtrace_test PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")

  foreach(t assert_test assert_fatal_test)
    add_executable(${t} ${ASSERT_DIR}/${t}.cpp)
    target_link_libraries(${t} PRIVATE breeze_assert Threads::Threads)
    set_target_properties(${t} PROPERTIES ENABLE_EXPORTS ON)
    target_compile_options(${t} PRIVATE -Wall -Wextra)
    add_test(NAME ${t} COMMAND ${t})
    set_tests_properties(${t} PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")
  endforeach()

  breeze_net_test(endpoint_test DIR endpoint)
  breeze_net_test(codec_test DIR codec)
  breeze_net_test(ws_codec_test DIR ws)
  breeze_net_test(ws_server_test DIR ws)

  # TLS 的测试：直接用 BoringSSL 造测试证书（testing/tls_test_util.h），所以测试自己也链 OpenSSL::SSL / Crypto。
  if(BREEZE_BUILD_NET_TLS)
    breeze_net_test(tls_layer_test DIR tls/internal LIB breeze_net_tls)
    breeze_net_test(tls_stream_test DIR tls LIB breeze_net_tls)
    foreach(t tls_layer_test tls_stream_test)
      target_link_libraries(${t} PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    endforeach()
  endif()

  # libFuzzer 目标（默认不构建，需要 clang）：-DBREEZE_BUILD_FUZZ=ON，并用 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined
  # 配置整个构建，让被测的库代码也被插桩；目标本身链 -fsanitize=fuzzer（自带 main）。用法见各文件头注释。
  option(BREEZE_BUILD_FUZZ "构建 libFuzzer 目标（ws_decode_fuzz / ws_http_fuzz / kcp_protocol_fuzz 等；需要 clang，见 base/net/ws/fuzz/ 与 base/net/fuzz/）" OFF)
  if(BREEZE_BUILD_FUZZ)
    if(NOT BREEZE_SANITIZE MATCHES "fuzzer-no-link")
      message(WARNING "BREEZE_BUILD_FUZZ 需要 -DBREEZE_SANITIZE=fuzzer-no-link,address,undefined，否则库代码没有覆盖率插桩，fuzz 基本等于盲打")
    endif()
    foreach(t ws_decode_fuzz ws_http_fuzz)
      add_executable(${t} ${NET_DIR}/ws/fuzz/${t}.cpp)
      target_link_libraries(${t} PRIVATE breeze_net)
      target_compile_options(${t} PRIVATE -Wall -Wextra)
      target_link_options(${t} PRIVATE -fsanitize=fuzzer)
    endforeach()
    # ikcp（vcpkg 的 kcp 端口）是没有插桩的静态库：覆盖率反馈与 asan 都进不到它里面（nm 里一个 __asan / __sanitizer_cov 符号都没有）。
    # fuzz 构建里用同一个 commit 的 ikcp.c 自己编一份、带着同样的 sanitizer 选项，以目标文件的形式直接加进需要它的 fuzz 目标：
    # 命令行上的目标文件总是被链入，vcpkg 静态库里的 ikcp.o 就不会再被拉进来（它的符号已经有了）。
    # 源码优先用 vcpkg 已下载的那份压缩包（离线可用），没有就从 GitHub 取；FETCHCONTENT_SOURCE_DIR_IKCP_SRC 可以指向本地源码目录。
    # 要和 vcpkg 端口用的是同一个 commit，下面会对照端口文件，对不上就警告。
    enable_language(C)
    include(FetchContent)
    set(IKCP_REF fbd716b257628036375b94061a38a188ea4ed0c8)
    set(IKCP_SHA512 7a2f5a4e6c71adbb9aae710062fc176d8e25df0345cb1fd45a61caeab542b10c7647008a7b71c2f7eb73256b4ec7c36913b490966dfec8b32ca1c8045eb6c867)
    set(IKCP_VCPKG_ARCHIVE "$ENV{VCPKG_ROOT}/downloads/skywind3000-kcp-${IKCP_REF}.tar.gz")
    if(EXISTS "${IKCP_VCPKG_ARCHIVE}")
      set(IKCP_URL "${IKCP_VCPKG_ARCHIVE}")
    else()
      set(IKCP_URL "https://github.com/skywind3000/kcp/archive/${IKCP_REF}.tar.gz")
    endif()
    if(EXISTS "$ENV{VCPKG_ROOT}/ports/kcp/portfile.cmake")
      file(READ "$ENV{VCPKG_ROOT}/ports/kcp/portfile.cmake" IKCP_PORTFILE)
      if(NOT IKCP_PORTFILE MATCHES "${IKCP_REF}")
        message(WARNING "vcpkg 的 kcp 端口用的不是 ${IKCP_REF}：fuzz 的 ikcp 与链接进库的不是同一份源码，更新 IKCP_REF / IKCP_SHA512")
      endif()
    endif()
    # SOURCE_SUBDIR 指向不存在的目录：只取源码，不执行 kcp 自己的 CMakeLists（它会再定义一个 kcp 目标）。
    FetchContent_Declare(ikcp_src
      URL "${IKCP_URL}"
      URL_HASH SHA512=${IKCP_SHA512}
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE
      SOURCE_SUBDIR breeze-no-cmake)
    FetchContent_MakeAvailable(ikcp_src)
    add_library(breeze_ikcp_instrumented OBJECT ${ikcp_src_SOURCE_DIR}/ikcp.c)
    # vcpkg 的 release 库带 NDEBUG（assert 关掉）；fuzz 要和线上一致，RelWithDebInfo 的 C 选项里也有 -DNDEBUG。
    # -fno-sanitize=null,object-size：ikcp.h 用 ((size_t)&((TYPE*)0)->MEMBER) 当 offsetof（IOFFSETOF），UBSan 把它报成
    # "member access within null pointer"，每个链表遍历都报一遍，会淹没真问题。clang 里 null 和 object-size 两个子检查各自独立地报它，
    # 只关 null 压不住（实测）。真正的空指针解引用 asan 仍会按 SEGV 报出来。
    target_compile_options(breeze_ikcp_instrumented PRIVATE -w -fno-sanitize=null,object-size)
    foreach(t kcp_session_fuzz kcp_pair_fuzz)
      add_executable(${t} ${NET_DIR}/fuzz/${t}.cpp $<TARGET_OBJECTS:breeze_ikcp_instrumented>)
      target_link_libraries(${t} PRIVATE breeze_net breeze_net_kcp)
      target_compile_options(${t} PRIVATE -Wall -Wextra)
      target_link_options(${t} PRIVATE -fsanitize=fuzzer)
    endforeach()
    # 共享内存环的消费者一侧：游标与记录区都是对端写的（base/shm/fuzz/）
    add_executable(shm_ring_fuzz ${SHM_DIR}/fuzz/shm_ring_fuzz.cpp)
    target_link_libraries(shm_ring_fuzz PRIVATE breeze_shm)
    target_compile_options(shm_ring_fuzz PRIVATE -Wall -Wextra)
    target_link_options(shm_ring_fuzz PRIVATE -fsanitize=fuzzer)
    # 其余不可信输入入口：KCP 数据报与会话、Agent 信封、LengthPrefix 解码、Endpoint 文本、shm 握手线格式（base/net/fuzz/）
    foreach(t kcp_protocol_fuzz envelope_fuzz length_prefix_fuzz endpoint_fuzz shm_wire_fuzz)
      add_executable(${t} ${NET_DIR}/fuzz/${t}.cpp)
      target_link_libraries(${t} PRIVATE breeze_net breeze_net_kcp breeze_net_agent breeze_net_shm)
      target_compile_options(${t} PRIVATE -Wall -Wextra)
      target_link_options(${t} PRIVATE -fsanitize=fuzzer)
    endforeach()
  endif()
  breeze_net_test(ws_frame_test DIR ws/internal)
  breeze_net_test(http_upgrade_test DIR ws/internal)
  breeze_net_test(unique_fd_test DIR socket)
  breeze_net_test(event_loop_test DIR loop)
  breeze_net_test(poller_test DIR loop NO_POLL)
  breeze_net_test(poller_selection_test DIR loop)
  breeze_net_test(connection_table_test DIR loop)
  breeze_net_test(group_registry_test DIR loop)
  breeze_net_test(stream_socket_test DIR stream/internal)
  breeze_net_test(stream_socket_config_test DIR stream/internal)
  # 这个测试替换全局 operator new / delete 来数分配次数，与 TSan 运行时自带的 operator new 重复定义，链接不了；
  # 它是单线程的数据结构测试，tsan 下也没有可看的东西。
  if(NOT BREEZE_SANITIZE MATCHES "thread")
    breeze_net_test(outbound_queue_test DIR stream/internal)
  endif()
  breeze_net_test(tcp_endpoint_test DIR tcp)
  breeze_net_test(uds_endpoint_test DIR uds)
  breeze_net_test(kcp_endpoint_test DIR kcp)
  breeze_net_test(socket_address_test DIR socket)
  breeze_net_test(tcp_server_test DIR tcp)
  breeze_net_test(uds_server_test DIR uds)
  breeze_net_test(event_loop_group_test DIR loop)
  breeze_net_test(connection_handle_test DIR connection)
  breeze_net_test(connection_test DIR connection)
  breeze_net_test(stream_server_test DIR stream)
  breeze_net_test(stream_client_test DIR stream)
  breeze_net_test(single_loop_test DIR stream)
  breeze_net_test(handshake_test DIR stream)
  breeze_net_test(layered_connection_test DIR stream)
  breeze_net_test(echo_test DIR testing)
  breeze_net_test(net_flow_test DIR testing)
  breeze_net_test(net_lifecycle_test DIR testing)
  breeze_net_test(net_chaos_test DIR testing)

  # kcp：协议与票据表是纯逻辑，不依赖 KCP；其余经 breeze_net_kcp。
  breeze_net_test(kcp_protocol_test DIR kcp LIB breeze_net_kcp)
  breeze_net_test(ticket_table_test DIR kcp/internal LIB breeze_net_kcp)
  breeze_net_test(kcp_session_test DIR kcp/internal LIB breeze_net_kcp)
  breeze_net_test(udp_socket_test DIR kcp/internal LIB breeze_net_kcp)
  breeze_net_test(kcp_server_test DIR kcp LIB breeze_net_kcp)
  breeze_net_test(kcp_client_test DIR kcp LIB breeze_net_kcp)
  breeze_net_test(kcp_test DIR testing LIB breeze_net_kcp)
  breeze_net_test(net_destroy_in_callback_test DIR testing LIB breeze_net_kcp)

  # 共享内存通道的握手与服务端 / 客户端。fd_passing_test 测通用的 UDS 传 fd（在 breeze_net 里）。
  breeze_net_test(fd_passing_test DIR stream/internal)
  breeze_net_test(shm_protocol_test DIR agent/shm LIB breeze_net_shm)
  breeze_net_test(shm_channel_test DIR testing LIB breeze_net_shm)
  breeze_net_test(shm_retention_test DIR testing LIB breeze_net_shm)
  breeze_net_test(envelope_test DIR agent LIB breeze_net_agent)
  breeze_net_test(shm_transport_test DIR testing LIB breeze_net_shm)
  breeze_net_test(agent_router_test DIR testing LIB breeze_net_agent)
  breeze_net_test(agent_client_test DIR testing LIB breeze_net_agent)
  breeze_net_test(agent_destroy_in_callback_test DIR testing LIB breeze_net_agent)

  # framework/net 的测试复用 base/net 的测试公共件（net_test_util.h 带 event_loop.h 与 stream_socket.h）。
  function(breeze_net_module_test name)
    add_executable(${name} ${NET_MODULE_DIR}/${name}.cpp ${NET_DIR}/testing/test_poller_env.cpp)
    target_link_libraries(${name} PRIVATE breeze_net_module)
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${BREEZE_TEST_ENV}")
    add_test(NAME ${name}_poll COMMAND ${name})
    set_tests_properties(${name}_poll PROPERTIES ENVIRONMENT "BREEZE_NET_TEST_POLLER=poll;${BREEZE_TEST_ENV}" LABELS poll)
  endfunction()

  breeze_net_module_test(main_loop_executor_test)
  breeze_net_module_test(net_module_test)
  # wss:// 的端到端用例要用 BoringSSL 现造证书（testing/tls_test_util.h）。
  if(BREEZE_BUILD_NET_TLS)
    target_link_libraries(net_module_test PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(net_module_test PRIVATE BREEZE_TEST_TLS=1)
  endif()
  breeze_net_module_test(net_module_agent_test)
  # NetModule(app) 的用例读仓库里真实的 config/common.yaml（net 段）
  target_compile_definitions(net_module_test PRIVATE BREEZE_CONFIG_DIR="${CONFIG_SCHEMA_ROOT}/..")

  # net 库内不抛、不 catch（设计 §4.11）。base/buffer 与 base/thread 是 net 的依赖（SharedBuffer 在 IO 线程分配、Thread 创建失败不抛），一并扫。
  add_test(NAME net_no_exceptions_test
    COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/${NET_TESTING_DIR}/check_no_exceptions.py
            ${CMAKE_SOURCE_DIR}/${NET_DIR} ${CMAKE_SOURCE_DIR}/${BUFFER_DIR} ${CMAKE_SOURCE_DIR}/${THREAD_DIR}
            ${CMAKE_SOURCE_DIR}/framework/net)
endif()

# 容器 bench：-DBREEZE_BUILD_CONTAINER_BENCH=ON 才构建（不联网）。用 Release 预设跑：cmake --preset release -DBREEZE_BUILD_CONTAINER_BENCH=ON
option(BREEZE_BUILD_CONTAINER_BENCH "构建 container_bench（FlatHashMap / LinkedHashMap 对比 std::unordered_map，用到 glibc 的 mallinfo2）" OFF)
option(BREEZE_BUILD_LUA_BINDING_BENCH "构建 breeze::lua_binding 基准（不依赖网络库）" OFF)
if(BREEZE_BUILD_LUA_BINDING_BENCH)
  add_executable(lua_binding_bench bench/lua_binding_bench.cpp)
  target_link_libraries(lua_binding_bench PRIVATE breeze_lua_binding breeze_lua_binding_ext)
  target_compile_options(lua_binding_bench PRIVATE -Wall -Wextra)
endif()

# lua_pb 基准：编解码三个量级（标量 / 嵌套+repeated / 16KB bytes）。
# 要用 lua_pb 那一段生成出来的测试描述符，所以描述符目标不存在时不建（没 protoc 就没有）。
option(BREEZE_BUILD_LUA_PB_BENCH "构建 breeze::lua_pb 基准（需要 protoc 生成测试描述符）" OFF)
if(BREEZE_BUILD_LUA_PB_BENCH AND TARGET lua_pb_test_descriptor)
  add_executable(lua_pb_bench bench/lua_pb_bench.cpp)
  target_link_libraries(lua_pb_bench PRIVATE breeze_lua_pb)
  target_compile_options(lua_pb_bench PRIVATE -Wall -Wextra)
  target_compile_definitions(lua_pb_bench PRIVATE
    LUA_PB_BENCH_DESCRIPTOR="${LUA_PB_TEST_PB_DIR}/lua_pb_test.pb")
  add_dependencies(lua_pb_bench lua_pb_test_descriptor)
endif()

if(BREEZE_BUILD_CONTAINER_BENCH AND BREEZE_BUILD_NET)
  add_executable(container_bench bench/container_bench.cpp)
  target_link_libraries(container_bench PRIVATE breeze_container)
  target_compile_options(container_bench PRIVATE -Wall -Wextra)
endif()

# 基线 bench：-DBREEZE_BUILD_BENCH=ON 才构建，默认关闭（要联网拉 muduo 源码）。
# 用 Release 预设跑：cmake --preset release -DBREEZE_BUILD_BENCH=ON
option(BREEZE_BUILD_BENCH "构建 net_bench（含 muduo 基线，需联网拉取源码）" OFF)
if(BREEZE_BUILD_BENCH AND BREEZE_BUILD_NET)
  include(FetchContent)
  # muduo 自己的 CMake 强制要求 Boost，还带 -Werror -Wconversion -std=c++11，所以只取源码：
  # SOURCE_SUBDIR 指向一个不存在的目录，FetchContent 就不会执行它的 CMakeLists。核心的 base/ 与 net/ 自己编。
  FetchContent_Declare(muduo
    GIT_REPOSITORY https://github.com/chenshuo/muduo.git
    GIT_TAG f1fc77e0c13b80e5086ff457362c8a86d1b609d4
    SOURCE_SUBDIR breeze-no-cmake)
  FetchContent_MakeAvailable(muduo)
  file(GLOB MUDUO_SRCS
    ${muduo_SOURCE_DIR}/muduo/base/*.cc
    ${muduo_SOURCE_DIR}/muduo/net/*.cc
    ${muduo_SOURCE_DIR}/muduo/net/poller/*.cc)
  # AsyncLogging 用 Boost 的 circular_buffer，bench 用不到异步日志，直接排除。
  list(FILTER MUDUO_SRCS EXCLUDE REGEX "/AsyncLogging\\.cc$")
  # muduo/net/boilerplate.cc 是个新建文件用的模板，include 的头文件大小写是 BoilerPlate.h，区分大小写的文件系统上找不到。
  list(FILTER MUDUO_SRCS EXCLUDE REGEX "/boilerplate\\.cc$")
  add_library(muduo_bench STATIC ${MUDUO_SRCS})
  # bench/muduo_shim 提供 boost/any.hpp（映射到 std::any），不引入 Boost。
  target_include_directories(muduo_bench PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/bench/muduo_shim ${muduo_SOURCE_DIR})
  target_link_libraries(muduo_bench PUBLIC Threads::Threads)
  # 第三方源码也跟随仓库全局的 C++26，不再单独钉 C++17。
  # muduo 的 Timestamp.cc 没有自己 include <ctime>（以前靠 Boost 间接带进来），强制补上。别人的代码，不看它的警告。
  target_compile_options(muduo_bench PRIVATE -w -include ctime)

  add_executable(net_bench bench/net_bench.cpp)
  target_link_libraries(net_bench PRIVATE breeze_net breeze_net_kcp breeze_net_module breeze_logger muduo_bench)
  # tls / ws / wss 传输：证书在进程内现造（testing/tls_test_util.h 用 BoringSSL），所以 bench 也链 OpenSSL。
  if(BREEZE_BUILD_NET_TLS)
    target_link_libraries(net_bench PRIVATE breeze_net_tls OpenSSL::SSL OpenSSL::Crypto)
  else()
    # 没有 TLS 的构建里 tls / ws / wss 走桩：编译时就去掉那三种传输（见 net_bench.cpp 的 BREEZE_BENCH_SECURE）。
    target_compile_definitions(net_bench PRIVATE BREEZE_BENCH_NO_TLS=1)
  endif()
  target_compile_definitions(net_bench PRIVATE BREEZE_BENCH_MUDUO=1)
  target_compile_options(net_bench PRIVATE -Wall -Wextra)
endif()

# Agent 与直连 UDS 的对比压测：-DBREEZE_BUILD_AGENT_BENCH=ON 才构建，默认关闭；不需要联网（与 net_bench 的 muduo 基线无关）。
# 跑法见 bench/run_agent.sh。
option(BREEZE_BUILD_AGENT_BENCH "构建 agent_bench（Agent 共享内存 / 仅 UDS 与直连 UDS 的对比压测）" OFF)
if(BREEZE_BUILD_AGENT_BENCH AND BREEZE_BUILD_NET)
  add_executable(agent_bench bench/agent_bench.cpp)
  target_link_libraries(agent_bench PRIVATE breeze_net_agent breeze_net breeze_logger)
  target_compile_options(agent_bench PRIVATE -Wall -Wextra)
  # ring_bench：共享内存环与进程内无锁队列的对比（只依赖 base/shm 与 base/queue），跑法见 bench/run_ring.sh。
  add_executable(ring_bench bench/ring_bench.cpp)
  target_link_libraries(ring_bench PRIVATE breeze_shm breeze_queue Threads::Threads)
  target_compile_options(ring_bench PRIVATE -Wall -Wextra)
  # wake_bench：睡着的线程 / 进程被唤醒要多久（eventfd + epoll、eventfd、futex、条件变量），不依赖任何库，跑法见 bench/run_wake.sh。
  add_executable(wake_bench bench/wake_bench.cpp)
  target_link_libraries(wake_bench PRIVATE Threads::Threads)
  target_compile_options(wake_bench PRIVATE -Wall -Wextra)
endif()
