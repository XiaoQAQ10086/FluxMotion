#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

#include "common/config.hpp"

namespace fm::nvof {

// Ordered from highest visual fidelity (0) to lowest GPU cost (4).
enum class NvofProfile : int {
    FullSlow = 0, // Full-res OFA SLOW   + Quality gated shader (best detail, <=1080p low-FPS)
    FullMed  = 1, // Full-res OFA MEDIUM + Balanced gated shader (high detail, Quality >1080p)
    FullFast = 2, // Full-res OFA FAST   + Balanced gated shader (2.45ms @1080p, full 4px cells!)
    HalfMed  = 3, // Half-res OFA MEDIUM + Balanced gated shader (2.08ms @2K, 100% full-res color!)
    HalfFast = 4, // Half-res OFA FAST   + Ultra-fast Perf shader (1.39ms @2K, max FPS!)
};

inline constexpr std::size_t kNvofProfileCount = 5;

inline const char* nvof_profile_name(NvofProfile p) noexcept {
    switch (p) {
    case NvofProfile::FullSlow: return "Full-Slow";
    case NvofProfile::FullMed:  return "Full-Med";
    case NvofProfile::FullFast: return "Full-Fast";
    case NvofProfile::HalfMed:  return "Half-Med";
    case NvofProfile::HalfFast: return "Half-Fast";
    default:                    return "Half-Med";
    }
}

inline bool profile_uses_half_res(NvofProfile p) noexcept {
    return p == NvofProfile::HalfMed || p == NvofProfile::HalfFast;
}

// Returns NVOF SDK perf tier: 0 = SLOW, 1 = MEDIUM, 2 = FAST
inline int profile_of_perf_level(NvofProfile p) noexcept {
    switch (p) {
    case NvofProfile::FullSlow: return 0;
    case NvofProfile::FullMed:  return 1;
    case NvofProfile::FullFast: return 2;
    case NvofProfile::HalfMed:  return 1;
    case NvofProfile::HalfFast: return 2;
    default:                    return 1;
    }
}

// Shader tier: 0 = Quality (gated + selective Catmull-Rom), 1 = Balanced (gated anti-ghosting), 2 = Perf (ultra-fast)
inline int profile_shader_tier(NvofProfile p) noexcept {
    switch (p) {
    case NvofProfile::FullSlow: return 0;
    case NvofProfile::FullMed:  return 1;
    case NvofProfile::FullFast: return 1;
    case NvofProfile::HalfMed:  return 1;
    case NvofProfile::HalfFast: return 2;
    default:                    return 1;
    }
}

struct NvofFlowDims {
    std::uint32_t of_width = 0;
    std::uint32_t of_height = 0;
    std::uint32_t grid_width = 0;
    std::uint32_t grid_height = 0;
    bool half_res = false;
    float flow_block_x = 4.0f;
    float flow_block_y = 4.0f;
    float flow_scale_x = 1.0f / 32.0f;
    float flow_scale_y = 1.0f / 32.0f;
};

// Computes pixel-exact OFA input size, grid size, and HLSL mapping parameters
// (works accurately for both even and odd resolutions like 1366x768 or 3440x1440).
inline NvofFlowDims compute_flow_dims(std::uint32_t full_w, std::uint32_t full_h,
                                      bool request_half, std::uint32_t grid_size = 4u) noexcept {
    NvofFlowDims d{};
    const bool allow_half = request_half && full_w >= 640u && full_h >= 480u;
    d.half_res = allow_half;
    if (allow_half) {
        // Round half dimensions up to even numbers for hardware OFA alignment
        d.of_width  = std::max<std::uint32_t>(320u, (((full_w + 1u) / 2u) + 1u) & ~1u);
        d.of_height = std::max<std::uint32_t>(240u, (((full_h + 1u) / 2u) + 1u) & ~1u);
    } else {
        d.of_width  = full_w;
        d.of_height = full_h;
    }
    d.grid_width  = (d.of_width  + grid_size - 1u) / grid_size;
    d.grid_height = (d.of_height + grid_size - 1u) / grid_size;

    const float sx = (d.of_width  > 0u) ? (static_cast<float>(full_w) / static_cast<float>(d.of_width))  : 1.0f;
    const float sy = (d.of_height > 0u) ? (static_cast<float>(full_h) / static_cast<float>(d.of_height)) : 1.0f;
    d.flow_block_x = static_cast<float>(grid_size) * sx;
    d.flow_block_y = static_cast<float>(grid_size) * sy;
    d.flow_scale_x = sx / 32.0f;
    d.flow_scale_y = sy / 32.0f;
    return d;
}

// Determines the initial NVOF profile from user configuration and swapchain resolution.
inline NvofProfile choose_initial_profile(const fm::config::Config& cfg,
                                          std::uint32_t width, std::uint32_t height) noexcept {
    const std::uint64_t pixels = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    const bool high_res = (pixels > 2'200'000ULL); // > 1080p (e.g. 1440p, Ultrawide, 4K)

    // Explicit [NVOF] overrides take top precedence
    if (cfg.nvof_flow_res != fm::config::NvofFlowResolution::Auto ||
        cfg.nvof_flow_quality != fm::config::NvofFlowQuality::Auto) {
        const bool want_half = (cfg.nvof_flow_res == fm::config::NvofFlowResolution::Half) ||
                               (cfg.nvof_flow_res == fm::config::NvofFlowResolution::Auto && high_res);
        if (want_half) {
            return (cfg.nvof_flow_quality == fm::config::NvofFlowQuality::Fast)
                       ? NvofProfile::HalfFast
                       : NvofProfile::HalfMed;
        }
        if (cfg.nvof_flow_quality == fm::config::NvofFlowQuality::Slow) {
            return NvofProfile::FullSlow;
        }
        if (cfg.nvof_flow_quality == fm::config::NvofFlowQuality::Fast) {
            return NvofProfile::FullFast;
        }
        return NvofProfile::FullMed;
    }

    switch (cfg.quality_mode) {
    case fm::config::QualityMode::Parity:
        // Quality mode: full-res SLOW at <=1080p, full-res MEDIUM at >1080p
        return high_res ? NvofProfile::FullMed : NvofProfile::FullSlow;
    case fm::config::QualityMode::Balanced:
        return high_res ? NvofProfile::HalfMed : NvofProfile::FullFast;
    case fm::config::QualityMode::Performance:
    case fm::config::QualityMode::UltraPerformance:
        return NvofProfile::HalfFast;
    case fm::config::QualityMode::Auto:
    default:
        // Empirically tuned sweet spots: <=1080p Full-Fast (2.45ms, 4px cells), >1080p Half-Med (2.08ms)
        return high_res ? NvofProfile::HalfMed : NvofProfile::FullFast;
    }
}

// Returns true when dynamic GPU-budget adaptation should be allowed to change profiles at runtime.
inline bool is_adaptive_enabled(const fm::config::Config& cfg) noexcept {
    if (cfg.nvof_gpu_budget_percent <= 0) return false;
    if (cfg.nvof_flow_res != fm::config::NvofFlowResolution::Auto) return false;
    if (cfg.nvof_flow_quality != fm::config::NvofFlowQuality::Auto) return false;
    return cfg.quality_mode == fm::config::QualityMode::Auto;
}

// Lightweight, zero-allocation GPU budget controller for NVOF adaptive mode switching.
// Tracks per-profile EMA GPU cost with warmup, hysteresis, and cooldown to prevent thrashing.
class NvofBudgetController {
public:
    static constexpr std::uint32_t kWarmupSamples = 6;
    static constexpr std::uint32_t kMinDecisionSamples = 18;
    static constexpr double kCooldownSeconds = 8.0;
    static constexpr double kUpgradeRetrySeconds = 45.0;
    static constexpr double kEmaAlpha = 0.18;

    void configure(const fm::config::Config& cfg, std::uint32_t width, std::uint32_t height, double now_sec) noexcept {
        adaptive_ = is_adaptive_enabled(cfg);
        budget_fraction_ = (cfg.nvof_gpu_budget_percent > 0)
                               ? (static_cast<double>(std::clamp(cfg.nvof_gpu_budget_percent, 5, 80)) / 100.0)
                               : 0.0;
        const std::uint64_t pixels = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
        high_res_ = (pixels > 2'200'000ULL);
        current_ = choose_initial_profile(cfg, width, height);
        reset_measurements(now_sec);
    }

    void reset_measurements(double now_sec) noexcept {
        ema_gpu_ms_.fill(-1.0);
        samples_.fill(0u);
        rejected_until_.fill(0.0);
        warmup_seen_ = 0u;
        last_switch_sec_ = now_sec;
        ema_frame_ms_ = 0.0;
    }

    [[nodiscard]] NvofProfile current() const noexcept { return current_; }
    [[nodiscard]] bool adaptive() const noexcept { return adaptive_; }
    [[nodiscard]] double current_ema_gpu_ms() const noexcept {
        return ema_gpu_ms_[static_cast<std::size_t>(current_)];
    }

    // Feed one measured GPU pair cost (ms) and real frame interval (ms).
    // Returns true if the controller decided to switch `current_` to a better profile.
    bool observe(double gpu_total_ms, double real_frame_ms, double now_sec) noexcept {
        if (!(gpu_total_ms > 0.0) || gpu_total_ms > 60.0) return false;
        if (real_frame_ms > 1.0 && real_frame_ms < 250.0) {
            ema_frame_ms_ = (ema_frame_ms_ <= 0.0)
                                ? real_frame_ms
                                : (ema_frame_ms_ + (real_frame_ms - ema_frame_ms_) * 0.12);
        }

        if (warmup_seen_ < kWarmupSamples) {
            ++warmup_seen_;
            return false;
        }

        const auto idx = static_cast<std::size_t>(current_);
        if (ema_gpu_ms_[idx] < 0.0) ema_gpu_ms_[idx] = gpu_total_ms;
        else ema_gpu_ms_[idx] += (gpu_total_ms - ema_gpu_ms_[idx]) * kEmaAlpha;
        ++samples_[idx];

        if (!adaptive_ || budget_fraction_ <= 0.0 || ema_frame_ms_ <= 0.0) return false;
        if (samples_[idx] < kMinDecisionSamples) return false;
        if (now_sec - last_switch_sec_ < kCooldownSeconds) return false;

        // Target GPU budget: fraction of real frame time, clamped to [1.8ms, 5.5ms]
        const double budget_ms = std::clamp(ema_frame_ms_ * budget_fraction_, 1.8, 5.5);
        const double cost_ms = ema_gpu_ms_[idx];

        // 1. Over budget -> step down one profile for higher FPS
        if (cost_ms > budget_ms * 1.18 && current_ != NvofProfile::HalfFast) {
            rejected_until_[idx] = now_sec + kUpgradeRetrySeconds;
            current_ = static_cast<NvofProfile>(static_cast<int>(current_) + 1);
            warmup_seen_ = 0u;
            samples_[static_cast<std::size_t>(current_)] = 0u;
            ema_gpu_ms_[static_cast<std::size_t>(current_)] = -1.0;
            last_switch_sec_ = now_sec;
            return true;
        }

        // 2. Plentiful headroom -> cautiously consider stepping up one profile
        // At >1080p, stay at HalfMed max in Auto (full-res OFA at 2K/4K is too heavy for Auto).
        // At <=1080p, allow stepping up to FullMed when frame > 20ms (<50 FPS).
        const NvofProfile min_profile = high_res_
                                            ? NvofProfile::HalfMed
                                            : ((ema_frame_ms_ >= 20.0) ? NvofProfile::FullMed : NvofProfile::FullFast);
        if (static_cast<int>(current_) > static_cast<int>(min_profile) && cost_ms < budget_ms * 0.50) {
            const auto cand = static_cast<NvofProfile>(static_cast<int>(current_) - 1);
            const auto cidx = static_cast<std::size_t>(cand);
            if (now_sec >= rejected_until_[cidx]) {
                current_ = cand;
                warmup_seen_ = 0u;
                samples_[cidx] = 0u;
                ema_gpu_ms_[cidx] = -1.0;
                last_switch_sec_ = now_sec;
                return true;
            }
        }

        return false;
    }

private:
    bool adaptive_ = true;
    bool high_res_ = false;
    double budget_fraction_ = 0.25;
    NvofProfile current_ = NvofProfile::HalfMed;
    std::array<double, kNvofProfileCount> ema_gpu_ms_{-1.0, -1.0, -1.0, -1.0, -1.0};
    std::array<std::uint32_t, kNvofProfileCount> samples_{};
    std::array<double, kNvofProfileCount> rejected_until_{};
    std::uint32_t warmup_seen_ = 0u;
    double last_switch_sec_ = 0.0;
    double ema_frame_ms_ = 0.0;
};

} // namespace fm::nvof
