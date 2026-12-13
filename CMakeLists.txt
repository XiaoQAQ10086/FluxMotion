cmake_minimum_required(VERSION 3.25)
project(FluxMotion VERSION 0.1.0 LANGUAGES C CXX ASM_MASM)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "FluxMotion targets Windows x64 only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Force static CRT (/MT) across ALL targets to eliminate MSVCP140/VCRUNTIME crashes
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
    add_compile_options(
        $<$<COMPILE_LANGUAGE:C,CXX>:/W4>
        $<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>
        $<$<COMPILE_LANGUAGE:CXX>:/permissive->
        $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
    )
    add_compile_definitions(
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        FLUXMOTION_VERSION="${PROJECT_VERSION}"
    )
endif()

# Output layout: keep proxy import libraries isolated so core NEVER links a proxy .lib
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# ==============================================================================
# Third-party: MinHook (BSD-2-Clause, compiled statically with /MT)
# ==============================================================================
add_library(minhook STATIC
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)
if(MSVC)
    target_compile_options(minhook PRIVATE /W0)
endif()

# ==============================================================================
# Common header-only library (Win32-independent logic, unit-testable)
# ==============================================================================
add_library(fluxmotion_common INTERFACE)
target_include_directories(fluxmotion_common INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")

# ==============================================================================
# Core Runtime DLL: fluxmotion\fluxmotion_core.dll
# ==============================================================================
add_library(fluxmotion_core SHARED
    src/core/gpu_probe.cpp
    src/core/telemetry_hud.cpp
    src/core/core_entry.cpp
    src/backends/driver_ai/nvp_driver_ai.cpp
    src/backends/driver_ai/vulkan_hooks.cpp
    src/backends/driver_ai/d3d11_bridge.cpp
    src/backends/nvof/nvof_session.cpp
    src/backends/nvof/nvof_synthesizer.cpp
    src/backends/nvof/nvof_vulkan.cpp
    src/backends/nvof/nvof_backend.cpp
)
target_include_directories(fluxmotion_core PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/nvof"
)
target_link_libraries(fluxmotion_core PRIVATE
    fluxmotion_common
    minhook
    setupapi
    bcrypt
    user32
    gdi32
)
set_target_properties(fluxmotion_core PROPERTIES
    OUTPUT_NAME "fluxmotion_core"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/fluxmotion"
)

# ==============================================================================
# Lightweight Proxy DLLs (single source compiled per proxy name + ASI plugin)
# ==============================================================================
function(add_fluxmotion_proxy target_name output_name def_file asm_file proxy_macro)
    add_library(${target_name} SHARED
        src/proxy/proxy_main.cpp
        ${asm_file}
        ${def_file}
    )
    target_link_libraries(${target_name} PRIVATE fluxmotion_common)
    target_compile_definitions(${target_name} PRIVATE
        ${proxy_macro}=1
        FLUXMOTION_PROXY_NAME_W=L"${output_name}"
        FLUXMOTION_PROXY_NAME_A="${output_name}"
    )
    # Isolate proxy import libraries to prevent accidental shadowing of system SDK .libs
    set_target_properties(${target_name} PROPERTIES
        OUTPUT_NAME "${output_name}"
        PREFIX ""
        IMPORT_PREFIX "fm_proxy_"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/proxy_implibs"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/proxies"
    )
endfunction()

add_fluxmotion_proxy(proxy_version  "version"  src/proxy/generated/version.def  src/proxy/generated/version.asm  FM_PROXY_VERSION)
add_fluxmotion_proxy(proxy_winmm    "winmm"    src/proxy/generated/winmm.def    src/proxy/generated/winmm.asm    FM_PROXY_WINMM)
add_fluxmotion_proxy(proxy_dbghelp  "dbghelp"  src/proxy/generated/dbghelp.def  src/proxy/generated/dbghelp.asm  FM_PROXY_DBGHELP)
add_fluxmotion_proxy(proxy_dinput8  "dinput8"  src/proxy/generated/dinput8.def  src/proxy/generated/dinput8.asm  FM_PROXY_DINPUT8)
add_fluxmotion_proxy(proxy_dxgi     "dxgi"     src/proxy/generated/dxgi.def     src/proxy/generated/dxgi.asm     FM_PROXY_DXGI)

# ASI Plugin (for Ultimate ASI Loader / CET plugins/)
add_library(fluxmotion_asi SHARED
    src/proxy/proxy_main.cpp
    src/proxy/generated/asi.def
)
target_link_libraries(fluxmotion_asi PRIVATE fluxmotion_common)
target_compile_definitions(fluxmotion_asi PRIVATE
    FM_PROXY_ASI=1
    FLUXMOTION_PROXY_NAME_W=L"FluxMotion.asi"
    FLUXMOTION_PROXY_NAME_A="FluxMotion.asi"
)
set_target_properties(fluxmotion_asi PROPERTIES
    OUTPUT_NAME "FluxMotion"
    SUFFIX ".asi"
    IMPORT_PREFIX "fm_proxy_"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/proxy_implibs"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/proxies"
)

# ==============================================================================
# Offline Unit Tests (CTest)
# ==============================================================================
enable_testing()
add_executable(fluxmotion_tests
    tests/test_suite.cpp
)
target_link_libraries(fluxmotion_tests PRIVATE
    fluxmotion_common
    bcrypt
)
add_test(NAME FluxMotionOfflineTests COMMAND fluxmotion_tests)
