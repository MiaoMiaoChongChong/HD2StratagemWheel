cmake_minimum_required(VERSION 3.24)
project(HD2StratagemWheel LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(HD2_ENABLE_ASAN "Enable MSVC AddressSanitizer on HD2RegressionTests (for memory-safety checks)" OFF)

add_executable(HD2StratagemWheel WIN32
    src/main.cpp
    src/app_runtime_utils.cpp
    src/hud_scan_service.cpp
    src/config.cpp
    src/hd2_settings.cpp
    src/stratagem_db.cpp
    src/capture.cpp
    src/hud_recognizer.cpp
    src/hud_cooldown_reader.cpp
    src/loadout_recognizer.cpp
    src/loadout_auto_equip.cpp
    src/wheel_overlay.cpp
    src/crosshair_overlay.cpp
    src/status_banner_overlay.cpp
    src/loadout_picker_overlay.cpp
    src/wiki_icon_fetcher.cpp
    src/input_engine.cpp
    src/gamepad_engine.cpp
    src/tray_icon.cpp
    src/settings_window.cpp
    src/updater.cpp
    src/app.rc
)

target_include_directories(HD2StratagemWheel PRIVATE
    src
    third_party
    third_party/webview2/build/native/include
)

target_compile_definitions(HD2StratagemWheel PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if (MSVC)
    target_compile_options(HD2StratagemWheel PRIVATE /W4 /utf-8 /EHsc /permissive-)
endif()

target_link_libraries(HD2StratagemWheel PRIVATE
    "${CMAKE_SOURCE_DIR}/third_party/webview2/build/native/x64/WebView2LoaderStatic.lib"
    user32
    gdi32
    ole32
    advapi32
    shell32
    dwmapi
    d3d11
    dxgi
    runtimeobject
    d2d1
    dwrite
    windowscodecs
    winhttp
    winmm
    version
    bcrypt
)

# Copy ui/ and data/ next to the built executable so build/HD2StratagemWheel.exe runs standalone.
add_custom_command(TARGET HD2StratagemWheel POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/ui" "$<TARGET_FILE_DIR:HD2StratagemWheel>/ui"
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:HD2StratagemWheel>/data"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/data/stratagems.json" "$<TARGET_FILE_DIR:HD2StratagemWheel>/data/stratagems.json"
)

add_executable(HD2RegressionTests
    tests/regression_tests.cpp
    src/config.cpp
    src/hd2_settings.cpp
    src/stratagem_db.cpp
    src/capture.cpp
    src/hud_recognizer.cpp
    src/hud_cooldown_reader.cpp
    src/loadout_recognizer.cpp
    src/loadout_auto_equip.cpp
    src/loadout_picker_overlay.cpp
    src/input_engine.cpp
    src/wiki_icon_fetcher.cpp
    src/gamepad_engine.cpp
    src/updater.cpp
)

target_include_directories(HD2RegressionTests PRIVATE
    src
    third_party
)

target_compile_definitions(HD2RegressionTests PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if (MSVC)
    target_compile_options(HD2RegressionTests PRIVATE /W4 /utf-8 /EHsc /permissive-)
    if (HD2_ENABLE_ASAN)
        target_compile_options(HD2RegressionTests PRIVATE /fsanitize=address /Zi)
        target_link_options(HD2RegressionTests PRIVATE /DEBUG /INCREMENTAL:NO)
    endif()
endif()

target_link_libraries(HD2RegressionTests PRIVATE
    user32
    gdi32
    ole32
    advapi32
    shell32
    d3d11
    dxgi
    runtimeobject
    d2d1
    dwrite
    windowscodecs
    winhttp
    winmm
    bcrypt
)

add_executable(HD2HudSettleProbe
    tools/hud_settle_probe.cpp
    src/config.cpp
    src/hd2_settings.cpp
    src/stratagem_db.cpp
    src/capture.cpp
    src/hud_recognizer.cpp
    src/input_engine.cpp
)

target_include_directories(HD2HudSettleProbe PRIVATE
    src
    tools
    third_party
)

target_compile_definitions(HD2HudSettleProbe PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

if (MSVC)
    target_compile_options(HD2HudSettleProbe PRIVATE /W4 /utf-8 /EHsc /permissive-)
endif()

target_link_libraries(HD2HudSettleProbe PRIVATE
    user32
    gdi32
    ole32
    advapi32
    shell32
    dwmapi
    d3d11
    dxgi
    runtimeobject
    windowscodecs
    winhttp
    winmm
)
