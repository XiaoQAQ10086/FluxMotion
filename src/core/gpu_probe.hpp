#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace fm::gpu {

struct GpuInfo {
    std::string name;
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
    int sm_major = 0;
    int sm_minor = 0;
    int mp_count = 0;
    std::uint64_t vram_mb = 0;
    bool cuda_available = false;

    int sm_code() const noexcept { return sm_major * 10 + sm_minor; }
    bool is_sm86() const noexcept { return sm_major == 8 && sm_minor == 6; }
    bool is_sm75() const noexcept { return sm_major == 7 && sm_minor == 5; }
    bool is_native_driver_ai() const noexcept {
        return (sm_major == 8 && sm_minor >= 9) || sm_major >= 9;
    }
};

struct ProbeResult {
    std::vector<GpuInfo> devices;
    GpuInfo primary;
    int cuda_driver_version = 0;
    bool has_nvidia = false;
    bool has_sm86 = false;
    bool has_sm75 = false;
    bool has_native_sm = false;
};

ProbeResult probe_gpus();

} // namespace fm::gpu
