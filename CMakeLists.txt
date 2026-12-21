cmake_minimum_required(VERSION 3.24)
project(MaskDeterministicEngine VERSION 3.0.0 LANGUAGES CXX RC)

if(NOT MSVC)
    message(FATAL_ERROR "MaskDeterministicEngine supports only Windows x64 with MSVC.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Force x64 architecture check
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "MaskDeterministicEngine requires a 64-bit (x86_64) target architecture.")
endif()

find_program(DOTNET_EXECUTABLE dotnet)

add_executable(MaskEngine
    src/main.cpp
    src/app_window.cpp
    src/app_commands.cpp
    src/app_tray.cpp
    src/app_settings_io.cpp
    src/app_engine_threads.cpp
    src/app_selftest.cpp
    src/app_model.cpp
    src/app_settings.cpp
    src/rule_model.cpp
    src/rule_compiler.cpp
    src/profile_json.cpp
    src/profile_json_v3.cpp
    src/ui_anim.cpp
    src/ui_gpu_renderer.cpp
    src/app_view.cpp
    src/app_view_canvas.cpp
    src/app_view_popovers.cpp
    src/app_view_keymap.cpp
    src/app_view_settings.cpp
    src/radial_overlay.cpp
    src/macro_recorder.cpp
    src/app_switcher.cpp
    src/timing_engine.cpp
    src/native_hid_transport.cpp
    src/hidmaestro_bridge.cpp
    src/input_pipeline.cpp
    src/gamepad_engine.cpp
    src/macro_runtime.cpp
    src/macro_runtime_avx2.cpp
    src/parallel_output_hub.cpp
    src/parallel_rule_scheduler.cpp
    src/eyedropper_overlay.cpp
    src/pixel_trigger_engine.cpp
    src/audio_trigger_engine.cpp
    src/complex_sequence_engine.cpp
    src/remap_engine.cpp
    src/watchdog.cpp
    resources/mask.rc
)

target_include_directories(MaskEngine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/resources
)

target_compile_definitions(MaskEngine PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
)

target_compile_options(MaskEngine PRIVATE
    /utf-8       # source and execution character sets are UTF-8, whatever the PC's code page
    /W4
    /wd4324
    /WX
    /permissive-
    /Zc:__cplusplus
    /EHsc
    $<$<CONFIG:Release>:/O2 /Oi /Ot /GL>
    $<$<CONFIG:RelWithDebInfo>:/O2 /Oi /Ot /Zi>
)

# Isolate AVX2 codegen strictly to the CPUID-gated runtime kernel TU.
set_source_files_properties(src/macro_runtime_avx2.cpp PROPERTIES
    COMPILE_OPTIONS "/arch:AVX2"
)

target_link_options(MaskEngine PRIVATE
    $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    /SUBSYSTEM:WINDOWS
)

# 100% Native Win32 links only — ZERO .NET / hostfxr / mscoree / coreclr dependency.
target_link_libraries(MaskEngine PRIVATE
    ole32
    setupapi
    comdlg32
    avrt
    d3d11
    dxgi
    d2d1
    dwrite
    d3dcompiler
    gameinput
    wtsapi32
    psapi
    dwmapi
    winmm
    user32
    shell32
    gdi32
    advapi32
    kernel32
)

# Optional dependency-tracked cold-path elevated UMDF2 virtual device provisioner.
# MaskEngine.exe has ZERO compile/link/runtime dependency on .NET; it launches MaskHidProvisioner.exe
# only out-of-process during cold-path hardware provisioning.
if(DOTNET_EXECUTABLE)
    set(MASK_PROVISIONER_STAMP "${CMAKE_CURRENT_BINARY_DIR}/provisioner-$<CONFIG>.stamp")
    add_custom_command(
        OUTPUT "${MASK_PROVISIONER_STAMP}"
        COMMAND ${CMAKE_COMMAND} -E env --unset=LIB
                "${DOTNET_EXECUTABLE}" build "${CMAKE_CURRENT_SOURCE_DIR}/src/provisioner/Mask.HIDMaestroProvisioner.csproj"
                -c Release
                -o "$<TARGET_FILE_DIR:MaskEngine>"
                --nologo
                -v quiet
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/lib/HIDMaestro.Core.dll"
                "$<TARGET_FILE_DIR:MaskEngine>/HIDMaestro.Core.dll"
        COMMAND ${CMAKE_COMMAND} -E touch "${MASK_PROVISIONER_STAMP}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/provisioner/Mask.HIDMaestroProvisioner.csproj"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/provisioner/Program.cs"
            "${CMAKE_CURRENT_SOURCE_DIR}/lib/HIDMaestro.Core.dll"
        COMMENT "Building MaskHidProvisioner.exe (cold-path only, triggered when provisioner inputs change)..."
        VERBATIM
    )
    add_custom_target(MaskProvisioner ALL DEPENDS "${MASK_PROVISIONER_STAMP}")
endif()
