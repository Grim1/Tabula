cmake_minimum_required(VERSION 3.20)
# The version lives here only: the code, the .exe version info and (via build.ps1) the installer use it.
project(tabula VERSION 0.2.7 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# WIN32: a tray app without a console window (--console attaches one for debugging).
add_executable(tabula WIN32
    src/main.cpp
    src/app.cpp
    src/tray.cpp
    src/capture.cpp
    src/encoder.cpp
    src/inject.cpp
    src/virtual_monitor.cpp
    src/usb_link.cpp
    src/nvenc_encoder.cpp
    res/tabula.rc
)
target_compile_definitions(tabula PRIVATE TABULA_VERSION="${PROJECT_VERSION}"
    TABULA_VER_MAJOR=${PROJECT_VERSION_MAJOR} TABULA_VER_MINOR=${PROJECT_VERSION_MINOR} TABULA_VER_PATCH=${PROJECT_VERSION_PATCH}
    UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)
target_compile_options(tabula PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W3 /permissive- /utf-8>)
target_link_options(tabula PRIVATE /ENTRY:mainCRTStartup)  # keep main() with the WIN32 subsystem
target_link_libraries(tabula PRIVATE dwmapi gdi32 iphlpapi shell32 advapi32
    d3d11 dxgi setupapi mfplat mf mfuuid ws2_32 user32 ole32 oleaut32 winmm)
