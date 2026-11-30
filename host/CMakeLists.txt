cmake_minimum_required(VERSION 3.20)
project(tabletdisplay CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(tabletdisplay
    src/main.cpp
    src/capture.cpp
    src/encoder.cpp
    src/inject.cpp
    src/virtual_monitor.cpp
    src/usb_link.cpp
    src/nvenc_encoder.cpp
)
target_compile_definitions(tabletdisplay PRIVATE UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)
target_compile_options(tabletdisplay PRIVATE /W3 /permissive- /utf-8)
target_link_libraries(tabletdisplay PRIVATE dwmapi gdi32 iphlpapi
    d3d11 dxgi setupapi mfplat mf mfuuid ws2_32 user32 ole32 oleaut32 winmm)
