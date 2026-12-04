cmake_minimum_required(VERSION 3.21)
project(TxKOpenXRProbe LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "The D3D11 probe requires Windows.")
endif()

set(BUILD_TESTING OFF CACHE BOOL "Build OpenXR SDK tests")
set(DYNAMIC_LOADER OFF CACHE BOOL "Build OpenXR as a shared library")
add_subdirectory(OpenXR-SDK EXCLUDE_FROM_ALL)

add_executable(txk_openxr_probe openxr_probe.cpp shared_texture.cpp stereo_panel.cpp game_feed.cpp game_projection.cpp)
target_compile_features(txk_openxr_probe PRIVATE cxx_std_17)
target_compile_definitions(txk_openxr_probe PRIVATE NOMINMAX)
target_link_libraries(txk_openxr_probe PRIVATE openxr_loader d3d11 dxgi)

set(TXK_LAUNCHER_DEMO_DIR "" CACHE PATH "Original January 2015 demo folder for launcher patch generation")
set(TXK_LAUNCHER_BRIDGE "" CACHE FILEPATH "Path to the Win32 txk_game_capture.dll for the launcher")
if(TXK_LAUNCHER_DEMO_DIR AND TXK_LAUNCHER_BRIDGE AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    enable_language(RC)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(launcher_payload "${CMAKE_CURRENT_BINARY_DIR}/launcher-payload")
    add_custom_command(OUTPUT "${launcher_payload}/payload.rc"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/launcher/generate_payload.py"
            "${TXK_LAUNCHER_DEMO_DIR}" "${TXK_LAUNCHER_BRIDGE}"
            "$<TARGET_FILE:txk_openxr_probe>" "${launcher_payload}"
        DEPENDS txk_openxr_probe "${TXK_LAUNCHER_BRIDGE}"
            "${TXK_LAUNCHER_DEMO_DIR}/TxK-DK2.exe"
            "${TXK_LAUNCHER_DEMO_DIR}/Graphics/Shaders/Vectors2_gs.cso"
            launcher/generate_payload.py launcher/resource_ids.h prepare_stereo_capture.py
            prepare_desktop_probe.py project_vector_shader.py calibrate_vector_shader.py
        VERBATIM)
    add_executable(txk_launcher WIN32 launcher/launcher.cpp "${launcher_payload}/payload.rc")
    set_target_properties(txk_launcher PROPERTIES OUTPUT_NAME "TxKLauncher")
    target_compile_features(txk_launcher PRIVATE cxx_std_17)
    target_compile_definitions(txk_launcher PRIVATE UNICODE _UNICODE NOMINMAX)
    target_include_directories(txk_launcher PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/launcher")
    target_link_libraries(txk_launcher PRIVATE openxr_loader bcrypt ole32 shell32 xinput9_1_0 comctl32)
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_library(txk_game_capture SHARED game_capture.cpp)
    target_compile_features(txk_game_capture PRIVATE cxx_std_17)
    target_link_libraries(txk_game_capture PRIVATE d3d11 dxgi ole32)
    add_library(txk_stage_audit SHARED game_capture.cpp stage_audit.cpp)
    target_compile_features(txk_stage_audit PRIVATE cxx_std_17)
    target_compile_definitions(txk_stage_audit PRIVATE TXK_STAGE_AUDIT)
    target_link_libraries(txk_stage_audit PRIVATE d3d11 dxgi ole32)
    add_executable(txk_texture_producer texture_producer.cpp)
    target_compile_features(txk_texture_producer PRIVATE cxx_std_17)
    target_link_libraries(txk_texture_producer PRIVATE d3d11 dxgi)
endif()
