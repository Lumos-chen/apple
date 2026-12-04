cmake_minimum_required(VERSION 3.16)
project(apple_board LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
add_compile_options(-Wall -Wextra)

# ---------------------------------------------------------------------------
#  后端二选一
# ---------------------------------------------------------------------------
#
#  这是本工程最重要的一个开关。前后处理（letterbox / postprocess）和
#  两个后端**共享同一份源码**，只有 IBackend 的实现换掉：
#
#    onnx  -> 在 PC(WSL x86_64) 上跑，当"参考实现"，用 ONNXRuntime
#    rknn  -> 交叉编译到板子上跑，用 librknnrt
#
#  对拍的全部意义就在于：两个后端产出的检测框必须一致（rtol 1e-3）。
#  所以这两个 .cpp 是**互斥编译**的，不会同时链进来。

set(APPLE_BACKEND "onnx" CACHE STRING "推理后端: onnx | rknn")
set_property(CACHE APPLE_BACKEND PROPERTY STRINGS onnx rknn)

set(APPLE_COMMON_SOURCES
    src/letterbox.cpp
    src/postprocess.cpp
    src/overlay.cpp
)

# 摄像头 + JPEG 编解码。**只给流水线用**：apple_bench 是离线喂 .raw 的，
# 不需要碰 V4L2 和 libjpeg。分开列是为了让"对拍工具"的依赖保持最小 ——
# 对拍工具能在任何地方编出来（包括板端原生），这件事本身有价值。
set(APPLE_CAMERA_SOURCES
    src/camera_v4l2.cpp
    src/jpeg.cpp
)

# 网络层：两个服务端 + 协议 + socket 公共件。
#
#   net_util    : send_all（MSG_NOSIGNAL）/ 探测本机 IP / 单调毫秒。两边共用
#   wire        : 定长头 + CRC16 + 拆包状态机 + 极简 JSON。**不碰 socket**，
#                 所以它自己就能被单元测试往死里打（test_wire）
#   mjpeg_server: 推流兜底。不依赖任何外部程序（不用 gst、不用 mediamtx）
#   meta_server : 检测结果的 TCP 通道，Qt 监控端用
#
# 这里全是纯 POSIX socket，**没有引入任何新依赖** —— 交叉编译的 sysroot
# 不用动（见 README 里"主动避开 OpenCV / RGA / FFmpeg"那段）。
set(APPLE_MJPEG_SOURCES
    src/net_util.cpp
    src/wire.cpp
    src/mjpeg_server.cpp
    src/meta_server.cpp
)

set(APPLE_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# ---------------------------------------------------------------------------
if(APPLE_BACKEND STREQUAL "onnx")

    set(ONNXRUNTIME_ROOT
        "/mnt/c/Users/Administrator/Desktop/秋招材料/实习/seatbelt/third_party/onnxruntime-linux-x64-1.12.0"
        CACHE PATH "ONNX Runtime Linux x86_64 包根目录")
    if(NOT EXISTS "${ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h")
        message(FATAL_ERROR
            "找不到 ONNX Runtime: ${ONNXRUNTIME_ROOT}\n"
            "用 -DONNXRUNTIME_ROOT=/path/to/onnxruntime-linux-x64-* 指定")
    endif()

    find_library(ONNXRUNTIME_LIBRARY NAMES onnxruntime
        PATHS ${ONNXRUNTIME_ROOT}/lib ${ONNXRUNTIME_ROOT}/lib64 NO_DEFAULT_PATH)
    if(NOT ONNXRUNTIME_LIBRARY)
        message(FATAL_ERROR "在 ${ONNXRUNTIME_ROOT}/lib 下找不到 libonnxruntime.so")
    endif()

    list(APPEND APPLE_INCLUDE_DIRS ${ONNXRUNTIME_ROOT}/include)
    set(APPLE_BACKEND_SOURCE src/backend_onnx.cpp)
    set(APPLE_BACKEND_LIBS ${ONNXRUNTIME_LIBRARY})
    set(APPLE_BACKEND_DEFINE APPLE_BACKEND_ONNX)
    set(APPLE_LINK_DIRS ${ONNXRUNTIME_ROOT}/lib)

    message(STATUS "后端      : ONNX Runtime (x86_64)")
    message(STATUS "ORT 根目录: ${ONNXRUNTIME_ROOT}")

# ---------------------------------------------------------------------------
elseif(APPLE_BACKEND STREQUAL "rknn")

    # rknn_api.h 用的是 SDK 自带的那份（3rdparty/librknn_api/include/），
    # 不是板子上的 —— 头文件各版本之间是稳定的，库才必须和板端一致。
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/rknn_api.h")
        message(FATAL_ERROR "缺 third_party/rknn_api.h")
    endif()

    # 交叉编译时从 sysroot 取 librknnrt.so；板端原生编译时直接取 /usr/lib。
    set(APPLE_SYSROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sysroot" CACHE PATH "aarch64 sysroot")

    # 原生编译：直接吃板子自己的 /usr，不用 third_party/sysroot。
    # 为什么需要这个开关而不是"让 find_library 自己找"：下面那些搜索路径
    # 全是 NO_DEFAULT_PATH 的（就是为了防止交叉编译时误抓到宿主机的库），
    # 于是板子上原生编译反而**什么都找不到** —— /usr/lib 不在列表里。
    # 而板子的 librknnrt.so 恰好在 /usr/lib（不是 /usr/lib/aarch64-linux-gnu）。
    option(APPLE_NATIVE "在板子上原生编译（用系统 /usr，不用 third_party/sysroot）" OFF)
    if(APPLE_NATIVE)
        list(APPEND APPLE_INCLUDE_DIRS /usr/include /usr/include/aarch64-linux-gnu)
        set(APPLE_LINK_DIRS /usr/lib /usr/lib/aarch64-linux-gnu)
        message(STATUS "原生编译  : ON（用板子的 /usr）")
    endif()

    list(APPEND APPLE_INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

    # sysroot 里的头（videodev2.h / rockchip/*.h / jpeglib.h）是**追加**进来的，
    # 不是 CMAKE_SYSROOT —— 那个迷你 sysroot 里没有 glibc，设成 CMAKE_SYSROOT
    # 会把交叉编译器自带的头搜索路径顶掉。见 tools/fetch_sysroot.sh 的说明。
    if(EXISTS "${APPLE_SYSROOT}/usr/include")
        list(APPEND APPLE_INCLUDE_DIRS ${APPLE_SYSROOT}/usr/include)
    endif()
    # ⚠️ **multiarch 子目录必须单独加**。Debian 把 jconfig.h 放在
    #    /usr/include/aarch64-linux-gnu/ 而不是 /usr/include/ 下，
    #    而 jpeglib.h 里是 #include <jconfig.h> —— 少了这一条，
    #    fetch_sysroot.sh 会把 jconfig.h 拉回来却依然编不过，
    #    报错是 "jconfig.h: No such file or directory"，看着像没拉下来。
    if(EXISTS "${APPLE_SYSROOT}/usr/include/aarch64-linux-gnu")
        list(APPEND APPLE_INCLUDE_DIRS ${APPLE_SYSROOT}/usr/include/aarch64-linux-gnu)
    endif()

    find_library(RKNNRT_LIBRARY NAMES rknnrt
        PATHS ${APPLE_SYSROOT}/usr/lib
              /usr/lib
              /usr/lib/aarch64-linux-gnu
        NO_DEFAULT_PATH)
    if(NOT RKNNRT_LIBRARY)
        message(FATAL_ERROR
            "找不到 librknnrt.so。\n"
            "  交叉编译：先跑 tools/fetch_sysroot.sh 把板子上的库拉下来\n"
            "  板端原生：加 -DAPPLE_NATIVE=ON，并确认板子上装了 librknnrt")
    endif()

    set(APPLE_BACKEND_SOURCE src/backend_rknn.cpp)
    set(APPLE_BACKEND_LIBS ${RKNNRT_LIBRARY})
    set(APPLE_BACKEND_DEFINE APPLE_BACKEND_RKNN)

    message(STATUS "后端      : RKNN (aarch64)")
    message(STATUS "librknnrt : ${RKNNRT_LIBRARY}")
    message(STATUS "sysroot   : ${APPLE_SYSROOT}")

else()
    message(FATAL_ERROR "APPLE_BACKEND 只能是 onnx 或 rknn，收到 '${APPLE_BACKEND}'")
endif()

# ---------------------------------------------------------------------------
#  libjpeg-turbo —— 摄像头 MJPG 解码（必须），MJPEG-over-HTTP 兜底要编码
# ---------------------------------------------------------------------------
#
#  为什么不用 find_package(JPEG)：交叉编译时它会把**宿主机**的
#  /usr/lib/x86_64-linux-gnu/libjpeg.so 找出来，链 aarch64 的目标文件时
#  才报 "file in wrong format"，到那时已经离现场很远了。所以显式指定路径。

if(APPLE_BACKEND STREQUAL "rknn")
    find_library(APPLE_JPEG_LIBRARY NAMES jpeg libjpeg
        PATHS ${APPLE_SYSROOT}/usr/lib/aarch64-linux-gnu
              ${APPLE_SYSROOT}/usr/lib
              /usr/lib/aarch64-linux-gnu
              /usr/lib
        NO_DEFAULT_PATH)
    if(NOT APPLE_JPEG_LIBRARY)
        message(FATAL_ERROR
            "找不到 aarch64 的 libjpeg.so。\n"
            "  交叉编译：板子上跑 sudo apt install libjpeg-turbo8-dev，\n"
            "            然后重跑 tools/fetch_sysroot.sh\n"
            "  板端原生：板子上跑 sudo apt install libjpeg-turbo8-dev\n"
            "（板子本来只装了运行时的 libjpeg-turbo8，**没有** .so 符号链接，\n"
            "  所以按 libjpeg.so 去找必然 MISS —— 这不是脚本的 bug。）")
    endif()
else()
    find_library(APPLE_JPEG_LIBRARY NAMES jpeg)
    if(NOT APPLE_JPEG_LIBRARY)
        message(FATAL_ERROR "PC 上找不到 libjpeg：sudo apt install libjpeg-turbo8-dev")
    endif()
endif()
message(STATUS "libjpeg   : ${APPLE_JPEG_LIBRARY}")

# ---------------------------------------------------------------------------
#  目标
# ---------------------------------------------------------------------------

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
#  apple_bench —— 离线对拍 / 基准测试（单线程，一张张喂）
# ---------------------------------------------------------------------------
add_executable(apple_bench
    src/apple_bench.cpp
    ${APPLE_COMMON_SOURCES}
    ${APPLE_BACKEND_SOURCE}
)
target_include_directories(apple_bench PRIVATE ${APPLE_INCLUDE_DIRS})
target_compile_definitions(apple_bench PRIVATE ${APPLE_BACKEND_DEFINE})
target_link_libraries(apple_bench PRIVATE ${APPLE_BACKEND_LIBS} Threads::Threads)
if(APPLE_LINK_DIRS)
    target_link_directories(apple_bench PRIVATE ${APPLE_LINK_DIRS})
endif()

# ---------------------------------------------------------------------------
#  apple_pipeline —— 三线程流水线（采集/推理/取流 + 单槽邮箱丢帧）
#
#  和 apple_bench 共享**同一份** letterbox/postprocess/overlay/backend，
#  差别只在"谁来喂帧"。所以流水线里跑出来的检测结果和 bench 是同一套数学，
#  不用再对一次拍。
# ---------------------------------------------------------------------------
add_executable(apple_pipeline
    src/apple_pipeline.cpp
    src/pipeline.cpp
    src/sources.cpp
    ${APPLE_CAMERA_SOURCES}
    ${APPLE_MJPEG_SOURCES}
    ${APPLE_COMMON_SOURCES}
    ${APPLE_BACKEND_SOURCE}
)
target_include_directories(apple_pipeline PRIVATE ${APPLE_INCLUDE_DIRS})
target_compile_definitions(apple_pipeline PRIVATE ${APPLE_BACKEND_DEFINE})
target_link_libraries(apple_pipeline PRIVATE ${APPLE_BACKEND_LIBS} ${APPLE_JPEG_LIBRARY} Threads::Threads)
if(APPLE_LINK_DIRS)
    target_link_directories(apple_pipeline PRIVATE ${APPLE_LINK_DIRS})
endif()

# ---------------------------------------------------------------------------
#  单元测试
#
#  这三个测试的共同点是**都不需要摄像头、不需要模型、不需要板子** ——
#  它们盯的都是"平时不跑、一跑就错"的代码：
#    mailbox : 丢帧逻辑（过供给下延迟必须有界）
#    jpeg    : MJPG 解码，含 6 种坏数据路径（摄像头偶尔给半张图）
#    yuyv    : YUYV->RGB，默认配置（MJPG）下根本不执行的那条分支
#  能在 PC 上跑死的 bug，就不该留到板子上插着摄像头才发现。
#
#  APPLE_BUILD_TESTS=OFF 用于板端原生编译：那一路只推 include/ src/ cmake/
#  和 CMakeLists.txt（tests/ 下的 .cpp 并不在板子上），不关掉的话 make 会
#  在 add_executable(test_mailbox tests/test_mailbox.cpp) 上直接失败。
#  板子上也不需要这些二进制 —— 测试在 PC 上跑就够了。
# ---------------------------------------------------------------------------
option(APPLE_BUILD_TESTS "编译单元测试目标（板端原生编译时关掉）" ON)

if(APPLE_BUILD_TESTS)
add_executable(test_mailbox tests/test_mailbox.cpp)
target_include_directories(test_mailbox PRIVATE include)
target_link_libraries(test_mailbox PRIVATE Threads::Threads)

add_executable(test_jpeg tests/test_jpeg.cpp src/jpeg.cpp)
target_include_directories(test_jpeg PRIVATE ${APPLE_INCLUDE_DIRS})
target_link_libraries(test_jpeg PRIVATE ${APPLE_JPEG_LIBRARY})

# 链接了 camera_v4l2.cpp（yuyv_to_rgb 住在里面），所以要有 linux/videodev2.h；
# 但**不打开任何设备** —— 这个测试只调那个纯函数。
add_executable(test_yuyv tests/test_yuyv.cpp src/camera_v4l2.cpp src/jpeg.cpp)
target_include_directories(test_yuyv PRIVATE ${APPLE_INCLUDE_DIRS})
target_link_libraries(test_yuyv PRIVATE ${APPLE_JPEG_LIBRARY})

# 协议层：CRC16 / 拆包状态机 / JSON 取值。
#
# **纯函数，不碰 socket、不要模型、不要数据**，所以跑得飞快 ——
# 而它盯的恰恰是"错了会导致偶尔少一帧、偶尔画歪一个框"的那一层。
# 那种 bug 在联调时表现为"大概是网络问题"，几乎不可能靠手工复现，
# 只能靠这种能逐字节喂的测试来钉。
add_executable(test_wire tests/test_wire.cpp src/wire.cpp)
target_include_directories(test_wire PRIVATE include)
add_test(NAME wire COMMAND test_wire)

enable_testing()
add_test(NAME mailbox COMMAND test_mailbox)

# 对拍数据要 cv2 生成（WSL 的 apple 环境），没生成时 test_yuyv 返回 2。
# 用 SKIP 而不是 FAIL：**"没跑"和"跑挂了"必须是两种结果**，
# 否则第一次 clone 下来的人会以为自己编错了。
add_test(NAME jpeg COMMAND test_jpeg)
add_test(NAME yuyv COMMAND test_yuyv ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/yuyv)
set_tests_properties(yuyv PROPERTIES SKIP_RETURN_CODE 2)

# CLI 冒烟：参数解析和早退路径。这些路径**不经过推理**，坏了在正常跑的时候
# 完全看不出来，所以只能靠这个钉住。判据是退出码（2 = 用法错，1 = 环境错）。
# 用 bash 显式调，不依赖文件的可执行位 —— 在 /mnt/c（drvfs）上那个位不可靠。
find_program(BASH_EXECUTABLE bash)
if(BASH_EXECUTABLE)
    add_test(NAME cli
        COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_cli.sh
                $<TARGET_FILE:apple_pipeline>)
else()
    message(STATUS "没找到 bash，跳过 cli 冒烟测试")
endif()

# MJPEG-over-HTTP 联调：起服务 + 真 curl 去拉。要模型和数据，所以是"重"测试
# （约 10 秒），但它验的是协议和线程 —— 这两样自己是测不了自己的。
# 没有 curl 就跳过：宁可少测一条，也不要一个永远失败的测试。
find_program(CURL_EXECUTABLE curl)
if(BASH_EXECUTABLE AND CURL_EXECUTABLE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/models/best_opset12.onnx")
    add_test(NAME mjpeg
        COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_mjpeg.sh
                $<TARGET_FILE:apple_pipeline>
                ${CMAKE_CURRENT_SOURCE_DIR}/models/best_opset12.onnx
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/orig
                18099)
    set_tests_properties(mjpeg PROPERTIES TIMEOUT 180)
else()
    message(STATUS "缺 bash/curl/模型，跳过 mjpeg 联调测试")
endif()

# 元数据通道联调：起服务 + 真 TCP 客户端上去收检测结果、下发阈值、验 ACK。
# 和 mjpeg 那条同样的道理 —— 验的是**协议和线程**，它们测不了自己。
if(BASH_EXECUTABLE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/models/best_opset12.onnx")
    add_test(NAME meta
        COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_meta.sh
                $<TARGET_FILE:apple_pipeline>
                ${CMAKE_CURRENT_SOURCE_DIR}/models/best_opset12.onnx
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/orig
                18098)
    set_tests_properties(meta PROPERTIES TIMEOUT 180)
else()
    message(STATUS "缺 bash/模型，跳过 meta 联调测试")
endif()

# FIFO 字节级核对：自己造纯色小图，写进管道，读端按帧切、逐帧验。
# 查的是**帧边界对齐** —— 部分写或少写一个字节，gst 那边从此永久花屏，
# 而"总字节数"这种判据是看不出来的。
if(BASH_EXECUTABLE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/models/best_opset12.onnx")
    add_test(NAME fifo
        COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_fifo.sh
                $<TARGET_FILE:apple_pipeline>
                ${CMAKE_CURRENT_SOURCE_DIR}/models/best_opset12.onnx
                96 64)
    set_tests_properties(fifo PROPERTIES TIMEOUT 120)
else()
    message(STATUS "缺 bash/模型，跳过 fifo 冒烟测试")
endif()

# rtsp.sh 的退出码约定（0 成功 / 1 缺件 / 2 用法错）。纯参数检查，很快。
if(BASH_EXECUTABLE)
    add_test(NAME rtsp_cli
        COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_rtsp_cli.sh)
endif()

# rtsp.sh 在**两种目录布局**下都要找得到 apple_pipeline：源码树里在 build-*/，
# 板子上是平铺的（deploy.sh 把 tools/ 下的东西都丢在 /opt/apple_board/ 根下）。
# 之前这个脚本没注册进 ctest，只能靠手工跑 —— 而它挡的恰恰是**只在板子上才暴露**
# 的那类错（写成"上一层"就指到 /opt 去了）。没编出二进制时它返回 2，跳过。
if(BASH_EXECUTABLE)
    add_test(NAME rtsp_layout
        COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_rtsp_layout.sh)
    set_tests_properties(rtsp_layout PROPERTIES SKIP_RETURN_CODE 2)

    # 真拉一路 RTSP 流下来数帧。**默认 SKIP** —— 它需要一台正在推流的服务端，
    # 不是自包含的测试，不该在没有流的时候报失败。
    # 用法：先起板端的 rtsp.sh，然后
    #     APPLE_RTSP_PROBE_URL=rtsp://<板子IP>:8554/live ctest -R rtsp_live --output-on-failure
    # 它会顺带检查**媒体时钟是否跟真实时钟一致** —— 也就是那条
    # filesrc do-timestamp=true 有没有被人删掉（删了会变成 2.4 倍快放）。
    add_test(NAME rtsp_live
        COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_rtsp_live.sh)
    set_tests_properties(rtsp_live PROPERTIES SKIP_RETURN_CODE 2)
endif()

# 这三个都不依赖后端，但用的是同一套 include 目录 —— 所以放在后端分支之后。
# （onnx 分支会给 include 目录追加 ORT 的路径，那对测试无害。）

endif()   # APPLE_BUILD_TESTS

# RPATH：板子上 librknnrt.so 在 /usr/lib，是系统路径，不需要额外 rpath；
# PC 上的 libonnxruntime.so 在包目录里，用 INSTALL_RPATH 指过去，免得还要设
# LD_LIBRARY_PATH。两条路都不需要动。
if(APPLE_BACKEND STREQUAL "onnx")
    set_target_properties(apple_bench apple_pipeline PROPERTIES
        BUILD_RPATH "${ONNXRUNTIME_ROOT}/lib"
        INSTALL_RPATH "${ONNXRUNTIME_ROOT}/lib")
endif()
