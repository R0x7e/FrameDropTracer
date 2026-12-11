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
    src/elevation_util.h
    src/elevation_util.cpp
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

# 免管理员合成探针
add_executable(elevation_probe tests/elevation_probe.cpp src/elevation_util.cpp)
target_include_directories(elevation_probe PRIVATE src)
target_compile_definitions(elevation_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(elevation_probe PRIVATE advapi32)

add_executable(file_io_probe tests/file_io_probe.cpp src/file_io_collector.cpp src/writer.cpp)
target_include_directories(file_io_probe PRIVATE src)
target_compile_definitions(file_io_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(file_io_probe PRIVATE advapi32 tdh)

add_executable(frame_time_probe tests/frame_time_probe.cpp src/frame_time.cpp src/writer.cpp)
target_include_directories(frame_time_probe PRIVATE src)
target_compile_definitions(frame_time_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(frame_time_probe PRIVATE advapi32 tdh)

if(MINGW)
    target_compile_options(elevation_probe PRIVATE -Wall -Wextra -O2)
    target_compile_options(file_io_probe PRIVATE -Wall -Wextra -O2)
    target_compile_options(frame_time_probe PRIVATE -Wall -Wextra -O2)
    target_link_options(elevation_probe PRIVATE -static)
    target_link_options(file_io_probe PRIVATE -static)
    target_link_options(frame_time_probe PRIVATE -static)
elseif(MSVC)
    target_compile_options(elevation_probe PRIVATE /W3 /O2 /utf-8)
    target_compile_options(file_io_probe PRIVATE /W3 /O2 /utf-8)
    target_compile_options(frame_time_probe PRIVATE /W3 /O2 /utf-8)
endif()
