cmake_minimum_required(VERSION 3.16)
project(qt_monitor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)          # Q_OBJECT 需要 moc；AUTOMOC 省掉手写规则
set(CMAKE_INCLUDE_CURRENT_DIR ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# 只找 Widgets + Network。
# **不用 Qt6Multimedia** —— 视频走 libavcodec（见 README）：
# jammy 的 Qt 6.2.4 多媒体后端还很早期，而我们要 rtsp_transport=tcp /
# nobuffer / low_delay 这些精确的延迟控制，Qt Multimedia 内部缓冲不透明。
find_package(Qt6 REQUIRED COMPONENTS Core Widgets Network)

# FFmpeg：用 pkg-config 找，不写死版本号。
# jammy 上是 libavcodec 58 / libavformat 58 / libswscale 5（即 FFmpeg 4.4.2）。
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavformat libavcodec libswscale libavutil)

add_executable(qt_monitor
    src/main.cpp
    src/main_window.cpp
    src/net_worker.cpp
    src/protocol.cpp
    src/types.cpp
    src/video_view.cpp
    src/video_worker.cpp
)
target_include_directories(qt_monitor PRIVATE src)
target_link_libraries(qt_monitor PRIVATE Qt6::Widgets Qt6::Network PkgConfig::FFMPEG)

if(NOT MSVC)
    target_compile_options(qt_monitor PRIVATE -Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
#  测试
# ---------------------------------------------------------------------------
# 只依赖 Qt6::Core（不需要 GUI），所以在没有显示的环境里也能跑。
enable_testing()

add_executable(test_protocol tests/test_protocol.cpp src/protocol.cpp)
target_include_directories(test_protocol PRIVATE src)
target_link_libraries(test_protocol PRIVATE Qt6::Core)
if(NOT MSVC)
    target_compile_options(test_protocol PRIVATE -Wall -Wextra)
endif()

add_test(NAME protocol COMMAND test_protocol)
