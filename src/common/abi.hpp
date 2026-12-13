#pragma once

#include <cstdint>

#ifdef _WIN32
#define FM_CALL __stdcall
#else
#define FM_CALL
#endif

namespace fm::abi {

inline constexpr std::uint32_t kAbiVersion = 1;

struct BootstrapRequest {
    std::uint32_t struct_size;
    std::uint32_t abi_version;
    const wchar_t* proxy_dir;   // Directory containing the loaded proxy DLL / ASI
    const wchar_t* proxy_name;  // Name of the proxy (e.g. L"version.dll")
};

struct RuntimeStatus {
    std::uint32_t struct_size;
    std::uint32_t abi_version;
    std::uint32_t initialized;
    std::uint32_t active_backend;        // 0=None, 1=DriverAI, 2=NVOF
    std::uint32_t gpu_sm_major;
    std::uint32_t gpu_sm_minor;
    std::uint64_t cuda_modules_rewritten;
    std::uint64_t cuda_modules_failed;
    std::uint32_t swapchain_wrapped;
    std::uint32_t d3d11_bridge_active;
    char state_summary[128];
};

using BootstrapFn = std::int32_t (FM_CALL*)(const BootstrapRequest* req);
using GetStatusFn = std::int32_t (FM_CALL*)(RuntimeStatus* out_status);
using ShutdownFn  = void (FM_CALL*)();

} // namespace fm::abi
