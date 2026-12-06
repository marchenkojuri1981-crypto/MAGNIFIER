cmake_minimum_required(VERSION 3.20)

project(ElectronicMagnifier LANGUAGES CXX)

if(NOT WIN32)
    message(WARNING "ElectronicMagnifier is intended to be built on Windows with MSVC. Generation will continue, but the resulting project can only be built on Windows.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_definitions(-DUNICODE -D_UNICODE -DNOMINMAX)

add_executable(ElectronicMagnifier WIN32
    src/main.cpp
    src/app.cpp
    src/monitor_manager.cpp
    src/capture_engine.cpp
    src/magnifier_window.cpp
    src/pointer_layers.cpp
    src/system_pointer.cpp
    src/tracking_manager.cpp
    src/view_follow.cpp
    src/input_manager.cpp
    src/input_reach.cpp
    src/hotkey_manager.cpp
    src/tray_icon.cpp
    src/config.cpp
    src/settings_dialog.cpp
    src/logger.cpp
    resources/app_icon.rc
)

target_include_directories(ElectronicMagnifier PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/resources
)

if (MSVC)
    # /utf-8: исходники сохранены в UTF-8 без BOM, без этого ключа русские строки
    # компилятор читает в системной кодировке и они превращаются в «кракозябры».
    target_compile_options(ElectronicMagnifier PRIVATE /W4 /permissive- /Zc:__cplusplus /utf-8)
    target_link_options(ElectronicMagnifier PRIVATE /SUBSYSTEM:WINDOWS)
else()
    # MinGW-w64 (в том числе кросс-сборка из Linux): точка входа wWinMain и
    # статическая линковка, чтобы exe не требовал DLL рантайма GCC.
    target_compile_options(ElectronicMagnifier PRIVATE -Wall -Wextra -municode)
    target_link_options(ElectronicMagnifier PRIVATE -municode -static)
endif()

target_link_libraries(ElectronicMagnifier PRIVATE
    d3d11
    dxgi
    dxguid
    d3dcompiler
    windowscodecs
    shcore
    user32
    gdi32
    shell32
    ole32
    oleaut32
    oleacc
    comctl32
    dwmapi
    wtsapi32
    advapi32
)

if (MSVC)
    target_link_libraries(ElectronicMagnifier PRIVATE uiautomationcore)
endif()

add_executable(StopMagnifier
    src/stop_magnifier.cpp
)

target_link_libraries(StopMagnifier PRIVATE
    user32
)

if (MSVC)
    target_compile_options(StopMagnifier PRIVATE /utf-8)
else()
    target_link_options(StopMagnifier PRIVATE -static)
endif()

# Проверочные программы. PointerLayersTest (разбор форм указателя) и ViewFollowTest (расчёты
# слежения вида за мышью и фокусом) от Windows не зависят, PointerWindowsTest проверяет чтение
# указателя через GDI и отрисовку через Direct3D, InputReachTest — что программа без прав
# администратора видит, пока активно окно администратора, TrackingFocusTest — как лупа узнаёт
# о смене фокуса в настоящих меню и выпадающих списках.
option(EM_BUILD_TESTS "Build the self-check programs" ON)

if (EM_BUILD_TESTS)
    add_executable(PointerLayersTest
        tests/pointer_layers_test.cpp
        src/pointer_layers.cpp
    )

    add_executable(ViewFollowTest
        tests/view_follow_test.cpp
        src/view_follow.cpp
    )

    add_executable(PointerWindowsTest
        tests/pointer_windows_test.cpp
        src/pointer_layers.cpp
        src/system_pointer.cpp
        src/magnifier_window.cpp
        src/capture_engine.cpp
        src/monitor_manager.cpp
        src/logger.cpp
    )

    target_link_libraries(PointerWindowsTest PRIVATE
        d3d11
        dxgi
        dxguid
        d3dcompiler
        shcore
        user32
        gdi32
        shell32
        ole32
        dwmapi
    )

    add_executable(InputReachTest
        tests/input_reach_test.cpp
        src/input_reach.cpp
    )

    target_link_libraries(InputReachTest PRIVATE
        user32
        gdi32
        advapi32
        shell32
    )

    add_executable(TrackingFocusTest
        tests/tracking_focus_test.cpp
        src/tracking_manager.cpp
        src/input_manager.cpp
        src/logger.cpp
    )

    target_link_libraries(TrackingFocusTest PRIVATE
        user32
        gdi32
        shell32
        shcore
        ole32
        oleaut32
        oleacc
    )

    if (MSVC)
        target_link_libraries(TrackingFocusTest PRIVATE uiautomationcore)
    endif()

    foreach(test_target PointerLayersTest ViewFollowTest PointerWindowsTest InputReachTest TrackingFocusTest)
        target_include_directories(${test_target} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/resources
        )
        if (MSVC)
            target_compile_options(${test_target} PRIVATE /W4 /permissive- /utf-8)
        else()
            target_compile_options(${test_target} PRIVATE -Wall -Wextra)
            target_link_options(${test_target} PRIVATE -static)
        endif()
    endforeach()
endif()
