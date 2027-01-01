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

# Every .cpp under src/<domain>/ is part of MaskEngine (the .NET provisioner lives in src/hid/provisioner
# and is built separately below). CONFIGURE_DEPENDS re-globs on build, so adding or splitting a file
# needs no edit here. See docs/FILE_MAP.md for what each folder owns.
file(GLOB_RECURSE MASK_ENGINE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
)
list(FILTER MASK_ENGINE_SOURCES EXCLUDE REGEX "/src/hid/provisioner/")
file(GLOB_RECURSE MASK_ENGINE_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

add_executable(MaskEngine
    ${MASK_ENGINE_SOURCES}
    ${MASK_ENGINE_HEADERS}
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

# Lets the handoff self-test delay threads at the points where they hand work over (core/handoff_test_hook.hpp).
option(MASK_HANDOFF_HOOKS "Test build: delay threads at handoff points" OFF)
if(MASK_HANDOFF_HOOKS)
    target_compile_definitions(MaskEngine PRIVATE MASK_HANDOFF_HOOKS)
endif()

target_compile_options(MaskEngine PRIVATE
    /utf-8       # source and execution character sets are UTF-8, whatever the PC's code page
    /MP          # compile this target's sources in parallel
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
set_source_files_properties(src/engine/macro_runtime_avx2.cpp PROPERTIES
    COMPILE_OPTIONS "/arch:AVX2"
)

target_link_options(MaskEngine PRIVATE
    $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    /SUBSYSTEM:WINDOWS
)

# 100% Native Win32 links only â€” ZERO .NET / hostfxr / mscoree / coreclr dependency.
target_link_libraries(MaskEngine PRIVATE
    ole32
    setupapi
    cfgmgr32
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
                "${DOTNET_EXECUTABLE}" build "${CMAKE_CURRENT_SOURCE_DIR}/src/hid/provisioner/Mask.HIDMaestroProvisioner.csproj"
                -c Release
                -o "$<TARGET_FILE_DIR:MaskEngine>"
                --nologo
                -v quiet
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/lib/HIDMaestro.Core.dll"
                "$<TARGET_FILE_DIR:MaskEngine>/HIDMaestro.Core.dll"
        COMMAND ${CMAKE_COMMAND} -E touch "${MASK_PROVISIONER_STAMP}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/hid/provisioner/Mask.HIDMaestroProvisioner.csproj"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/hid/provisioner/Program.cs"
            "${CMAKE_CURRENT_SOURCE_DIR}/lib/HIDMaestro.Core.dll"
        COMMENT "Building MaskHidProvisioner.exe (cold-path only, triggered when provisioner inputs change)..."
        VERBATIM
    )
    add_custom_target(MaskProvisioner ALL DEPENDS "${MASK_PROVISIONER_STAMP}")
endif()
