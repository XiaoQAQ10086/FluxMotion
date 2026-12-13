#include "core/gpu_probe.hpp"

#include <windows.h>

namespace fm::gpu {

ProbeResult probe_gpus() {
    ProbeResult res;

    HMODULE nvcuda = GetModuleHandleW(L"nvcuda.dll");
    if (!nvcuda) {
        nvcuda = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!nvcuda) return res;

    using CuInitFn = int (WINAPI*)(unsigned);
    using CuDriverVerFn = int (WINAPI*)(int*);
    using CuDeviceGetCountFn = int (WINAPI*)(int*);
    using CuDeviceGetNameFn = int (WINAPI*)(char*, int, int);
    using CuDeviceGetAttributeFn = int (WINAPI*)(int*, int, int);
    using CuDeviceTotalMemFn = int (WINAPI*)(std::size_t*, int);

    const auto cuInit = reinterpret_cast<CuInitFn>(GetProcAddress(nvcuda, "cuInit"));
    const auto cuDrvVer = reinterpret_cast<CuDriverVerFn>(GetProcAddress(nvcuda, "cuDriverGetVersion"));
    const auto cuCount = reinterpret_cast<CuDeviceGetCountFn>(GetProcAddress(nvcuda, "cuDeviceGetCount"));
    const auto cuName = reinterpret_cast<CuDeviceGetNameFn>(GetProcAddress(nvcuda, "cuDeviceGetName"));
    const auto cuAttr = reinterpret_cast<CuDeviceGetAttributeFn>(GetProcAddress(nvcuda, "cuDeviceGetAttribute"));
    const auto cuTotalMem = reinterpret_cast<CuDeviceTotalMemFn>(GetProcAddress(nvcuda, "cuDeviceTotalMem_v2"));
    if (!cuInit || !cuCount || !cuAttr) return res;

    if (cuInit(0) != 0) return res;
    if (cuDrvVer) cuDrvVer(&res.cuda_driver_version);
    int count = 0;
    if (cuCount(&count) != 0 || count <= 0) return res;

    for (int i = 0; i < count; ++i) {
        GpuInfo info;
        info.vendor_id = 0x10DEu;
        info.cuda_available = true;
        char name_buf[256]{};
        if (cuName && cuName(name_buf, sizeof(name_buf), i) == 0) {
            info.name = name_buf;
        } else {
            info.name = "NVIDIA CUDA Device " + std::to_string(i);
        }
        cuAttr(&info.sm_major, 75, i); // CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR
        cuAttr(&info.sm_minor, 76, i); // CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR
        cuAttr(&info.mp_count, 16, i); // CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT
        if (cuTotalMem) {
            std::size_t bytes = 0;
            if (cuTotalMem(&bytes, i) == 0) info.vram_mb = bytes / (1024ull * 1024ull);
        }

        res.has_nvidia = true;
        if (info.is_sm86()) res.has_sm86 = true;
        if (info.is_sm75()) res.has_sm75 = true;
        if (info.is_native_driver_ai()) res.has_native_sm = true;
        if (res.devices.empty()) res.primary = info;
        res.devices.push_back(std::move(info));
    }

    // Prefer an SM86 or native SM device as primary if multi-GPU
    for (const auto& d : res.devices) {
        if (d.is_sm86() || d.is_native_driver_ai()) {
            res.primary = d;
            break;
        }
    }
    return res;
}

} // namespace fm::gpu
