cmake_minimum_required(VERSION 3.24)

project(ScreenReplay VERSION 0.10.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "ScreenReplay supports Windows 10/11 x64 only")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ScreenReplay requires a 64-bit toolchain")
endif()

option(SR_BUILD_TESTS "Build unit tests" ON)
option(SR_BUILD_CLI "Build headless CLI/test tool" ON)
option(SR_BUILD_UI "Build the Win32/Direct2D UI" ON)
option(SR_ENABLE_WGC "Enable Windows Graphics Capture window capture (requires Windows SDK 10.0.19041+)" ON)

set(SR_FFMPEG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg" CACHE PATH "FFmpeg shared-dev prefix (include/, lib/, bin/)")
set(SR_NVCODEC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nv-codec-headers" CACHE PATH "nv-codec-headers prefix")

if(NOT EXISTS "${SR_FFMPEG_DIR}/include/libavformat/avformat.h")
    message(FATAL_ERROR "FFmpeg development files not found in ${SR_FFMPEG_DIR}. Run scripts/fetch-deps.ps1 first.")
endif()

add_compile_definitions(
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    SR_VERSION="${PROJECT_VERSION}"
    SR_VERSION_W=L"${PROJECT_VERSION}"
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8 /EHsc /bigobj /Zc:__cplusplus /MP /wd4100 /wd4244 /wd4267 /wd4324)
    add_compile_options($<$<CONFIG:Release>:/O2> $<$<CONFIG:Release>:/Oi> $<$<CONFIG:Release>:/Gy> $<$<CONFIG:Release>:/GL>)
    add_link_options($<$<CONFIG:Release>:/LTCG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

# ----------------------------------------------------------------------------- core library
set(SR_CORE_SOURCES
    src/common/Common.cpp
    src/common/Json.cpp
    src/common/Logger.cpp
    src/common/Localization.cpp
    src/common/Settings.cpp
    src/buffer/ReplayBuffer.cpp
    src/hotkeys/HotkeyManager.cpp
    src/media/MediaTypes.cpp
    src/media/AacEncoder.cpp
    src/media/MediaMuxer.cpp
    src/media/MediaRemuxer.cpp
    src/media/PacketPool.cpp
    src/encoder/NvEncoder.cpp
    src/encoder/GpuConverter.cpp
    src/hardware/HardwareDetector.cpp
    src/capture/CaptureEngine.cpp
    src/audio/AudioEngine.cpp
    src/recording/VideoPipeline.cpp
    src/recording/RecordingSession.cpp
    src/recording/RecordingManager.cpp
    src/storage/StorageManager.cpp
    src/storage/Screenshot.cpp
    src/perf/PerformanceMonitor.cpp
    src/triggers/EventTriggerEngine.cpp
    src/triggers/ProcessWatcher.cpp
    src/gallery/GalleryManager.cpp
    src/editor/ClipEditor.cpp
    src/app/AppCore.cpp
    src/app/UpdateChecker.cpp
)

# C++/WinRT headers for Windows Graphics Capture (window capture). Present in the Windows SDK.
file(GLOB _sr_cppwinrt_dirs "C:/Program Files (x86)/Windows Kits/10/Include/*/cppwinrt")
if(_sr_cppwinrt_dirs)
    list(SORT _sr_cppwinrt_dirs)
    list(GET _sr_cppwinrt_dirs -1 _sr_cppwinrt_latest)
    if(EXISTS "${_sr_cppwinrt_latest}/winrt/Windows.Graphics.Capture.h")
        set(SR_CPPWINRT_INCLUDE "${_sr_cppwinrt_latest}" CACHE PATH "C++/WinRT headers directory")
        add_compile_definitions(SR_HAVE_WGC=1)
    endif()
endif()

add_library(ScreenReplayCore STATIC ${SR_CORE_SOURCES})
target_include_directories(ScreenReplayCore PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${SR_NVCODEC_DIR}/include"
)
if(SR_CPPWINRT_INCLUDE)
    target_include_directories(ScreenReplayCore SYSTEM PUBLIC "${SR_CPPWINRT_INCLUDE}")
    target_link_libraries(ScreenReplayCore PUBLIC windowsapp)
endif()
target_include_directories(ScreenReplayCore PRIVATE "${SR_FFMPEG_DIR}/include")

set(SR_FFMPEG_LIBS
    "${SR_FFMPEG_DIR}/lib/avformat.lib"
    "${SR_FFMPEG_DIR}/lib/avcodec.lib"
    "${SR_FFMPEG_DIR}/lib/avutil.lib"
    "${SR_FFMPEG_DIR}/lib/swscale.lib"
    "${SR_FFMPEG_DIR}/lib/swresample.lib"
    "${SR_FFMPEG_DIR}/lib/avfilter.lib"
)
target_link_libraries(ScreenReplayCore PUBLIC
    d3d11 dxgi d3dcompiler dwmapi windowscodecs ole32 oleaut32 uuid shlwapi version
    advapi32 user32 gdi32 shell32 pdh psapi mmdevapi winhttp bcrypt gdiplus
    ${SR_FFMPEG_LIBS}
)

# Copy FFmpeg runtime DLLs next to executables.
function(sr_copy_runtime_dlls target)
    if(EXISTS "${SR_FFMPEG_DIR}/bin")
        file(GLOB _sr_dlls "${SR_FFMPEG_DIR}/bin/*.dll")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_sr_dlls} "$<TARGET_FILE_DIR:${target}>"
            COMMENT "Copying FFmpeg runtime DLLs for ${target}")
    endif()
endfunction()

# ----------------------------------------------------------------------------- CLI / smoke tool
if(SR_BUILD_CLI)
    add_executable(sr_cli src/tools/SrCli.cpp)
    target_link_libraries(sr_cli PRIVATE ScreenReplayCore)
    sr_copy_runtime_dlls(sr_cli)
endif()

# ----------------------------------------------------------------------------- UI
if(SR_BUILD_UI AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/App.cpp")
    add_executable(ScreenReplay WIN32
        src/ui/App.cpp
        src/ui/Pages.cpp
        src/ui/Pages2.cpp
        src/ui/PagesEditor.cpp
        src/ui/MediaPlayer.cpp
        src/ui/Ui.cpp
        src/ui/TrayManager.cpp
        res/ScreenReplay.rc
    )
    target_include_directories(ScreenReplay PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/res")
    target_link_libraries(ScreenReplay PRIVATE ScreenReplayCore d2d1 dwrite windowscodecs mf mfplat mfplay mfuuid evr)
    sr_copy_runtime_dlls(ScreenReplay)
    set_target_properties(ScreenReplay PROPERTIES OUTPUT_NAME "ScreenReplay")
endif()

# ----------------------------------------------------------------------------- tests
if(SR_BUILD_TESTS)
    enable_testing()
    add_executable(sr_tests
        tests/test_main.cpp
        tests/test_json_settings.cpp
        tests/test_replay_buffer.cpp
        tests/test_hotkeys.cpp
        tests/test_media.cpp
        tests/test_app.cpp
        tests/test_editor.cpp
    )
    target_link_libraries(sr_tests PRIVATE ScreenReplayCore)
    sr_copy_runtime_dlls(sr_tests)
    add_test(NAME sr_unit_tests COMMAND sr_tests)
endif()

# ----------------------------------------------------------------------------- install / packaging
install(TARGETS sr_cli RUNTIME DESTINATION .)
if(TARGET ScreenReplay)
    install(TARGETS ScreenReplay RUNTIME DESTINATION .)
endif()
install(DIRECTORY "${SR_FFMPEG_DIR}/bin/" DESTINATION . FILES_MATCHING PATTERN "*.dll")
install(FILES README.md CHANGELOG.md DESTINATION .)
