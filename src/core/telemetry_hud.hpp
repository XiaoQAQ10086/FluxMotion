#pragma once

#include <windows.h>

#include <cstdint>

#include "common/config.hpp"

namespace fm::telemetry {

struct OverlayShmSnapshot {
    bool shm_available = false;
    bool pid_matches = false;
    bool sm_active = false;
    std::uint32_t err_mask = 0;
    std::uint32_t api_code = 0;
    std::uint32_t reported_pid = 0;
    std::uint32_t flags = 0;
    const char* api_name() const noexcept {
        switch (api_code) {
        case 0x0A:  return "D3D11";
        case 0x80:  return "D3D12";
        case 0x100: return "Vulkan";
        default:    return "Unknown";
        }
    }
};

struct FrameStats {
    double game_fps = 0.0;
    double out_fps = 0.0;
    double avg_frame_ms = 0.0;
    double p95_frame_ms = 0.0;
    double low1_fps = 0.0;
    double avg_present_ms = 0.0;
    std::uint64_t total_frames = 0;
};

// Read-only poll of NVIDIA's Global\{52813408-...}+0xCB4 telemetry block
OverlayShmSnapshot query_nvidia_overlay_shm() noexcept;

// Start/stop the background telemetry & zero-GPU-overhead layered HUD thread
void start(const fm::config::Config& cfg, const char* backend_tag);
void stop();

// Hot-path lock-free frame recorder (< 30 ns, zero heap allocations, zero locks)
void record_present_sample(double present_call_ms, const char* api_tag, HWND game_hwnd) noexcept;

// Notify the HUD/telemetry system of detected API / active SwapChain state
void notify_api_activity(const char* api_tag, HWND game_hwnd, bool native_wrapped) noexcept;
bool has_any_graphics_activity() noexcept;

// Latest computed stats snapshot (safe to call anytime)
FrameStats latest_stats() noexcept;

} // namespace fm::telemetry
