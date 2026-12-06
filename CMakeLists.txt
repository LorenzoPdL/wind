cmake_minimum_required(VERSION 3.20)

project(wind_overlay LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "wind_overlay targets Windows 10 1809+ only.")
endif()

# Link the CRT statically so distributed binaries run without requiring the VC++ Redistributable.
if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(WIND_BUILD_TESTS "Build smoke tests" ON)

# Warning / language flags applied to every target we build.
function(wind_apply_compile_options target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /EHsc)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

# ------------------------------------------------------------------------------
# wind_core: everything except the process entry point and app controller, so a
# smoke test executable can link the same capture/render code.
# ------------------------------------------------------------------------------
add_library(wind_core STATIC
    src/core/AppConfig.cpp
    src/core/MonitorUtil.cpp
    src/core/MouseBindingHook.cpp
    src/core/MouseSpeedHook.cpp
    src/drawing/StrokeEngine.cpp
    src/graphics/GraphicsDevice.cpp
    src/graphics/ScreenCapture.cpp
    src/graphics/FreezeCanvas.cpp
    src/ui/ConfigPanel.cpp
    src/ui/CursorManager.cpp
    src/ui/FloatingToolbox.cpp
    src/ui/RadialMenu.cpp
)

target_include_directories(wind_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(wind_core PUBLIC
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    NTDDI_VERSION=0x0A000006
    _WIN32_WINNT=0x0A00
)

# shcore is intentionally absent: GetDpiForMonitor is resolved at runtime.
target_link_libraries(wind_core PUBLIC
    d3d11
    d2d1
    dwrite
    dcomp
    dxgi
    dxguid
    dwmapi
    shell32
    ole32
    user32
    gdi32
)

wind_apply_compile_options(wind_core)

# ------------------------------------------------------------------------------
# wind_overlay: the tray-resident Win32 GUI application.
# ------------------------------------------------------------------------------
add_executable(wind_overlay WIN32
    src/main.cpp
    src/core/AppController.cpp
)

target_link_libraries(wind_overlay PRIVATE wind_core)
wind_apply_compile_options(wind_overlay)

if(MINGW)
    # wWinMain entry point and static runtime under MinGW.
    target_link_options(wind_overlay PRIVATE -municode -static)
endif()

# ------------------------------------------------------------------------------
# Optional smoke test.
# ------------------------------------------------------------------------------
if(WIND_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_test.cpp")
    enable_testing()
    add_executable(wind_smoke_test tests/smoke_test.cpp)
    target_link_libraries(wind_smoke_test PRIVATE wind_core)
    wind_apply_compile_options(wind_smoke_test)
    add_test(NAME wind_smoke_test COMMAND wind_smoke_test)
endif()

# Seeded fuzz test: AppConfig parsing + StrokeEngine vs a full-replay pixel
# oracle. Run manually with other seeds: wind_fuzz_test <seed> <rounds>.
if(WIND_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz_test.cpp")
    enable_testing()
    add_executable(wind_fuzz_test tests/fuzz_test.cpp)
    target_link_libraries(wind_fuzz_test PRIVATE wind_core windowscodecs)
    wind_apply_compile_options(wind_fuzz_test)
    add_test(NAME wind_fuzz_test COMMAND wind_fuzz_test)
endif()
