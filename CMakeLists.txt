cmake_minimum_required(VERSION 3.16)
project(FrameDropTracer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "FrameDropTracer 仅支持 Windows 目标（可用 MinGW 交叉编译）")
endif()

add_executable(FrameDropTracer
    src/main.cpp
    src/util.h
    src/config.h
    src/writer.h
    src/writer.cpp
    src/process_name_cache.h
    src/pdh_util.h
    src/system_info.h
    src/system_info.cpp
    src/system_metrics.h
    src/system_metrics.cpp
    src/process_metrics.h
    src/process_metrics.cpp
    src/etw_session.h
    src/etw_session.cpp
    src/event_collector.h
    src/event_collector.cpp
    src/frame_time.h
    src/frame_time.cpp
    src/file_io_collector.h
    src/file_io_collector.cpp
    src/thermal_metrics.h
    src/thermal_metrics.cpp
    src/window_focus.h
    src/window_focus.cpp
    src/marker.h
    src/marker.cpp
)

target_compile_definitions(FrameDropTracer PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

target_link_libraries(FrameDropTracer PRIVATE
    advapi32
    pdh
    psapi
    ole32
    oleaut32
    wbemuuid
    user32
    winmm
    tdh
)

if(MINGW)
    target_compile_options(FrameDropTracer PRIVATE -Wall -Wextra -O2)
    # 静态链接 libgcc/libstdc++，避免目标机缺运行库
    target_link_options(FrameDropTracer PRIVATE -static)
elseif(MSVC)
    target_compile_options(FrameDropTracer PRIVATE /W3 /O2 /utf-8)
endif()
