cmake_minimum_required(VERSION 3.24)
project(VirCam LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options(/W4 /permissive- /EHsc /utf-8)

set(VIRCAM_DEFS WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00 UNICODE _UNICODE)
set(VIRCAM_MF_LIBS mfplat mf mfuuid mfreadwrite mfsensorgroup ole32)

# ---- core: phone transport, decoding, frame distribution (no UI, no COM registration) ----
add_library(vircam_core STATIC
    core/adb.cpp
    core/autostart.cpp
    core/socket.cpp
    core/lan.cpp
    core/tether.cpp
    core/h264_decoder_mf.cpp
    core/frame_hub.cpp
    core/host_engine.cpp
    core/settings.cpp
    core/h264_sps.cpp
    core/color_convert.cpp)
target_compile_definitions(vircam_core PRIVATE ${VIRCAM_DEFS})
target_include_directories(vircam_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(vircam_core PUBLIC ws2_32 iphlpapi advapi32 mfplat mf ole32 wmcodecdspuuid mfsensorgroup)

# ---- MF virtual camera media source (loaded into the Frame Server service and into reader apps) ----
add_library(vircam_source SHARED
    source/dllmain.cpp
    source/activator.cpp
    source/media_source.cpp
    source/media_stream.cpp
    source/frame_client.cpp
    source/source_log.cpp
    core/color_convert.cpp)
target_compile_definitions(vircam_source PRIVATE ${VIRCAM_DEFS})
target_include_directories(vircam_source PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(vircam_source PRIVATE mfplat mf mfsensorgroup ole32 advapi32)
target_link_options(vircam_source PRIVATE "/DEF:${CMAKE_CURRENT_SOURCE_DIR}/source/vircam_source.def")

# ---- console host (development and CI; the tray UI wraps the same core later) ----
add_executable(vircam_host host/main.cpp)
target_compile_definitions(vircam_host PRIVATE ${VIRCAM_DEFS})
target_link_libraries(vircam_host PRIVATE vircam_core)

# ---- probe: lists MF cameras and grabs raw frames from the virtual camera ----
add_executable(vcam_probe tools/vcam_probe.cpp)
target_compile_definitions(vcam_probe PRIVATE ${VIRCAM_DEFS})
target_link_libraries(vcam_probe PRIVATE ${VIRCAM_MF_LIBS})

# ---- decode_test: measures the MF H.264 decoder's buffering delay on a saved Annex-B stream ----
add_executable(decode_test tools/decode_test.cpp)
target_compile_definitions(decode_test PRIVATE ${VIRCAM_DEFS})
target_link_libraries(decode_test PRIVATE vircam_core mf mfuuid)

# ---- tray app: notification-area icon + preview window (uses the same engine as the console host) ----
add_executable(vircam_tray WIN32 tray/tray.cpp tray/guide_dialog.cpp tray/tray.rc)
target_compile_definitions(vircam_tray PRIVATE ${VIRCAM_DEFS})
target_link_options(vircam_tray PRIVATE "/MANIFEST:NO")
target_link_libraries(vircam_tray PRIVATE vircam_core user32 gdi32 shell32 uxtheme dwmapi msimg32 comctl32)

# ---- installer / uninstaller: copies the payload next to it, registers the media source (HKLM) ----
add_executable(vircam_setup WIN32 installer/setup_main.cpp installer/setup.rc core/autostart.cpp)
target_compile_definitions(vircam_setup PRIVATE ${VIRCAM_DEFS})
target_include_directories(vircam_setup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_options(vircam_setup PRIVATE "/MANIFEST:NO")
target_link_libraries(vircam_setup PRIVATE advapi32 shell32 ole32 uuid comctl32 user32 gdi32)
