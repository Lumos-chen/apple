# aarch64 交叉编译工具链（RK3588 板端）
#
# 用法：
#     cmake -B build-board -DAPPLE_BACKEND=rknn \
#           -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-toolchain.cmake
#
# ⚠️ 注意这里**没有**设 CMAKE_SYSROOT。
#
# third_party/sysroot 是我们从板子上逐个文件 scp 回来的**迷你** sysroot：
# 只有 librknnrt.so / librockchip_mpp.so 和几个 rockchip 头，
# **没有 glibc、没有 libstdc++**。把它设成 CMAKE_SYSROOT 会让编译器
# 自带的头/库搜索路径被顶掉，报一堆找不到 stdio.h。
#
# 正确做法是把它当成"额外的搜索路径"：头文件在 CMakeLists 里 add_include_directories，
# 库用 find_library 的 PATHS 指过去。真正提供 glibc 的是
# /usr/aarch64-linux-gnu（g++-aarch64-linux-gnu 装的），和这个 sysroot 互不干扰。

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(APPLE_CROSS_PREFIX "aarch64-linux-gnu" CACHE STRING "交叉编译器前缀")

find_program(APPLE_CROSS_CXX
    NAMES ${APPLE_CROSS_PREFIX}-g++ ${APPLE_CROSS_PREFIX}-g++-11 ${APPLE_CROSS_PREFIX}-g++-12)
if(NOT APPLE_CROSS_CXX)
    message(FATAL_ERROR
        "找不到 ${APPLE_CROSS_PREFIX}-g++。\n"
        "在 WSL 里装（需要 sudo 密码）：\n"
        "    sudo apt install g++-aarch64-linux-gnu\n"
        "\n"
        "逃生门：板端原生编译等价可用，不用交叉编译器 ——\n"
        "    tools/build_board.sh --native   （板子上 apt install build-essential cmake）")
endif()
set(CMAKE_CXX_COMPILER ${APPLE_CROSS_CXX})

find_program(APPLE_CROSS_AR NAMES ${APPLE_CROSS_PREFIX}-ar)
if(APPLE_CROSS_AR)
    set(CMAKE_AR ${APPLE_CROSS_AR})
endif()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)   # 主机工具（cmake/python）从主机找
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)    # 库：sysroot 优先，也允许主机路径
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)

# 别让 CMake 拿主机的 /usr/lib/x86_64-linux-gnu 去猜
set(CMAKE_FIND_PACKAGE_PREFER_CONFIG ON)
