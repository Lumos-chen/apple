cmake_minimum_required(VERSION 3.16)
project(apple_damage_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------------------
#  依赖
# ---------------------------------------------------------------------------
#
#  OpenCV：默认用系统装的（Ubuntu 22.04 上是 4.5.4，够用）。
#          如果要换成别处的预编译包，用 -DAPPLE_OPENCV_ROOT=/path/to/opencv-linux-x64-*
#
#          注意：seatbelt 的 third_party 里那份 opencv-linux-x64-4.10.0 是给
#          Ubuntu 24.04 编的（要 GLIBC_2.38 / CXXABI_1.3.15），在 22.04 上加载不了，
#          别指到那儿去。要用它得先把 WSL 升到 24.04。
#
#  ONNX Runtime：用第三方的预编译包，只有 .so 和头文件，不需要联网下。
#          这个 1.12 版只要求 GLIBC_2.14，22.04 (2.35) 上没问题。
#

set(APPLE_OPENCV_ROOT "" CACHE PATH "预编译 OpenCV 包根目录；留空则用系统安装的 OpenCV")

if(APPLE_OPENCV_ROOT)
    if(NOT EXISTS "${APPLE_OPENCV_ROOT}/lib/x86_64-linux-gnu/cmake/opencv4/OpenCVConfig.cmake")
        message(FATAL_ERROR "APPLE_OPENCV_ROOT 下找不到 OpenCVConfig.cmake: ${APPLE_OPENCV_ROOT}")
    endif()
    set(OpenCV_DIR "${APPLE_OPENCV_ROOT}/lib/x86_64-linux-gnu/cmake/opencv4"
        CACHE PATH "OpenCV 的 CMake 配置目录" FORCE)
endif()

find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs videoio highgui)

set(ONNXRUNTIME_ROOT "$ENV{APPLE_ORT_ROOT}" CACHE PATH "ONNX Runtime Linux x86_64 包根目录")
if(NOT ONNXRUNTIME_ROOT)
    set(ONNXRUNTIME_ROOT
        "/mnt/c/Users/Administrator/Desktop/秋招材料/实习/seatbelt/third_party/onnxruntime-linux-x64-1.12.0"
        CACHE PATH "ONNX Runtime Linux x86_64 包根目录" FORCE)
endif()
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

# ---------------------------------------------------------------------------

add_executable(apple_detect
    src/apple_preprocess.cpp
    src/apple_postprocess.cpp
    src/apple_detector.cpp
    src/main.cpp
)

target_include_directories(apple_detect PRIVATE
    include
    ${ONNXRUNTIME_ROOT}/include
    ${OpenCV_INCLUDE_DIRS}
)

target_link_libraries(apple_detect PRIVATE
    ${ONNXRUNTIME_LIBRARY}
    ${OpenCV_LIBS}
)

target_compile_options(apple_detect PRIVATE -Wall -Wextra -Wpedantic)

# 把 ORT 的 .so 目录写进 RPATH，跑的时候不用设 LD_LIBRARY_PATH。
# 系统 OpenCV 在默认搜索路径里，不用管。
set_target_properties(apple_detect PROPERTIES
    BUILD_RPATH "${ONNXRUNTIME_ROOT}/lib"
)
