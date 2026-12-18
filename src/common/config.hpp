#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fm::config {

enum class BackendPreference { Auto, DriverAI, NVOF };
enum class ActivationMode { InProcess, Passive };
enum class QualityMode { Auto, Parity, Balanced, Performance, UltraPerformance };
enum class NvofFlowResolution { Auto, Full, Half };
enum class NvofFlowQuality { Auto, Slow, Medium, Fast };

inline const char* backend_pref_name(BackendPreference b) noexcept {
    switch (b) {
    case BackendPreference::Auto:     return "Auto";
    case BackendPreference::DriverAI: return "DriverAI";
    case BackendPreference::NVOF:     return "NVOF";
    default:                          return "Auto";
    }
}

inline const char* quality_mode_name(QualityMode m) noexcept {
    switch (m) {
    case QualityMode::Auto:             return "Auto";
    case QualityMode::Parity:           return "Quality";
    case QualityMode::Balanced:         return "Balanced";
    case QualityMode::Performance:      return "Performance";
    case QualityMode::UltraPerformance: return "UltraPerformance";
    default:                            return "Auto";
    }
}

inline const char* quality_mode_short(QualityMode m) noexcept {
    switch (m) {
    case QualityMode::Auto:             return "Auto";
    case QualityMode::Parity:           return "Qual";
    case QualityMode::Balanced:         return "Bal";
    case QualityMode::Performance:      return "Perf";
    case QualityMode::UltraPerformance: return "Ultra";
    default:                            return "Auto";
    }
}

inline const char* nvof_flow_res_name(NvofFlowResolution r) noexcept {
    switch (r) {
    case NvofFlowResolution::Auto: return "Auto";
    case NvofFlowResolution::Full: return "Full";
    case NvofFlowResolution::Half: return "Half";
    default:                       return "Auto";
    }
}

inline const char* nvof_flow_quality_name(NvofFlowQuality q) noexcept {
    switch (q) {
    case NvofFlowQuality::Auto:   return "Auto";
    case NvofFlowQuality::Slow:   return "Slow";
    case NvofFlowQuality::Medium: return "Medium";
    case NvofFlowQuality::Fast:   return "Fast";
    default:                      return "Auto";
    }
}

struct Config {
    bool enabled = true;
    BackendPreference backend = BackendPreference::Auto;

    // Performance / Quality preset (Auto = smart adaptive per GPU & resolution)
    QualityMode quality_mode = QualityMode::Auto;
    bool allow_sm86_rewrite = true;
    ActivationMode activation = ActivationMode::InProcess;
    std::string nvpresent_path;
    bool enable_vulkan = true;
    int overlay_telemetry = -1;      // -1 = Auto (on), 0 = Off, 1 = On
    int force_triple_buffering = -1; // -1 = Auto (on except Quality), 0 = Off, 1 = On
    int max_frame_latency = -1;      // -1 = Auto (0; 3 in UltraPerformance), 0 = GameNative, 1..4 = explicit
    float flow_divisor = 0.0f;
    int attn_prune = 0;
    bool trace_cuda_submissions = false;

    // [NVOF] Hardware optical-flow tuning (Auto = resolution + GPU-budget adaptive)
    NvofFlowResolution nvof_flow_res = NvofFlowResolution::Auto;
    NvofFlowQuality nvof_flow_quality = NvofFlowQuality::Auto;
    int nvof_gpu_budget_percent = 25; // 0 = unlimited, 5..80 = target max % of real frame time

    // [D3D11Bridge]
    bool d3d11_bridge_enabled = true;
    bool d3d11_use_shared_fence = true;
    bool d3d11_allow_tearing = true;

    // [Overlay]
    bool hud_enabled = true;
    std::uint32_t hud_toggle_vk = 0x79; // VK_F10
    std::uint32_t mode_cycle_vk = 0;
    int hud_pos_x = 16;
    int hud_pos_y = 16;
    int hud_opacity = 215;

    // [Logging]
    int log_level = 2;
    std::string log_directory = "fluxmotion\\logs";
    int periodic_stats_seconds = 10;

    // Validation issues collected during parsing (never silent)
    std::vector<std::string> warnings;

    [[nodiscard]] bool effective_overlay_telemetry() const noexcept {
        if (overlay_telemetry == 0) return false;
        if (overlay_telemetry == 1) return true;
        return true;
    }

    [[nodiscard]] bool effective_triple_buffering() const noexcept {
        if (force_triple_buffering == 0) return false;
        if (force_triple_buffering == 1) return true;
        return quality_mode != QualityMode::Parity;
    }

    [[nodiscard]] int effective_max_frame_latency() const noexcept {
        if (max_frame_latency >= 0) return max_frame_latency;
        return (quality_mode == QualityMode::UltraPerformance) ? 3 : 0;
    }

    [[nodiscard]] float effective_flow_divisor(QualityMode /*active_mode*/) const noexcept {
        return 2.50f;
    }

    [[nodiscard]] int effective_attn_prune(QualityMode /*active_mode*/) const noexcept {
        return 0;
    }
};

namespace detail {

inline std::string trim(std::string_view sv) {
    std::size_t b = 0;
    while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
    std::size_t e = sv.size();
    while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
    return std::string(sv.substr(b, e - b));
}

inline std::string to_lower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

inline bool parse_bool(std::string_view v, bool& out) {
    const auto low = to_lower(v);
    if (low == "1" || low == "true" || low == "on" || low == "yes") {
        out = true;
        return true;
    }
    if (low == "0" || low == "false" || low == "off" || low == "no") {
        out = false;
        return true;
    }
    return false;
}

inline bool parse_int(std::string_view v, int& out, int min_v, int max_v) {
    if (v.empty()) return false;
    try {
        std::size_t idx = 0;
        const std::string s(v);
        const int parsed = std::stoi(s, &idx, 0);
        if (idx != s.size()) return false;
        if (parsed < min_v || parsed > max_v) return false;
        out = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

inline bool parse_float(std::string_view v, float& out, float min_v, float max_v) {
    if (v.empty()) return false;
    try {
        std::size_t idx = 0;
        const std::string s(v);
        const float parsed = std::stof(s, &idx);
        if (idx != s.size()) return false;
        if (parsed < min_v || parsed > max_v) return false;
        out = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

inline bool parse_auto_or_bool(std::string_view v, int& out) {
    const auto low = to_lower(v);
    if (low == "auto" || low == "-1") { out = -1; return true; }
    bool b = false;
    if (parse_bool(v, b)) { out = b ? 1 : 0; return true; }
    return false;
}

inline bool parse_backend_pref(std::string_view v, BackendPreference& out) {
    const auto low = to_lower(v);
    if (low == "auto") { out = BackendPreference::Auto; return true; }
    if (low == "driverai" || low == "driver" || low == "ai") { out = BackendPreference::DriverAI; return true; }
    if (low == "nvof" || low == "opticalflow") { out = BackendPreference::NVOF; return true; }
    return false;
}

inline bool parse_quality_mode(std::string_view v, QualityMode& out) {
    const auto low = to_lower(v);
    if (low == "auto") { out = QualityMode::Auto; return true; }
    if (low == "parity" || low == "quality" || low == "high") { out = QualityMode::Parity; return true; }
    if (low == "balanced" || low == "bal") { out = QualityMode::Balanced; return true; }
    if (low == "performance" || low == "perf" || low == "fast") { out = QualityMode::Performance; return true; }
    if (low == "ultraperformance" || low == "ultra" || low == "maxfps") { out = QualityMode::UltraPerformance; return true; }
    return false;
}

inline bool parse_nvof_flow_res(std::string_view v, NvofFlowResolution& out) {
    const auto low = to_lower(v);
    if (low == "auto") { out = NvofFlowResolution::Auto; return true; }
    if (low == "full") { out = NvofFlowResolution::Full; return true; }
    if (low == "half") { out = NvofFlowResolution::Half; return true; }
    return false;
}

inline bool parse_nvof_flow_quality(std::string_view v, NvofFlowQuality& out) {
    const auto low = to_lower(v);
    if (low == "auto") { out = NvofFlowQuality::Auto; return true; }
    if (low == "slow" || low == "high" || low == "quality") { out = NvofFlowQuality::Slow; return true; }
    if (low == "medium" || low == "med" || low == "balanced") { out = NvofFlowQuality::Medium; return true; }
    if (low == "fast" || low == "performance" || low == "low") { out = NvofFlowQuality::Fast; return true; }
    return false;
}

inline bool parse_vk_key(std::string_view v, std::uint32_t& out) {
    const auto low = to_lower(v);
    if (low == "none" || low == "off" || low == "0") {
        out = 0;
        return true;
    }
    if (low.size() >= 2 && low[0] == 'f') {
        int fnum = 0;
        if (parse_int(std::string_view(low).substr(1), fnum, 1, 24)) {
            out = static_cast<std::uint32_t>(0x6F + fnum); // VK_F1 = 0x70
            return true;
        }
    }
    if (low == "home")       { out = 0x24; return true; }
    if (low == "end")        { out = 0x23; return true; }
    if (low == "insert" || low == "ins") { out = 0x2D; return true; }
    if (low == "pause")      { out = 0x13; return true; }
    if (low == "scrolllock") { out = 0x91; return true; }
    int num = 0;
    if (parse_int(low, num, 0x08, 0xFE)) {
        out = static_cast<std::uint32_t>(num);
        return true;
    }
    return false;
}

} // namespace detail

inline Config parse_ini_text(std::string_view text) {
    Config cfg;
    std::istringstream iss{std::string(text)};
    std::string line;
    std::string section;
    std::size_t line_no = 0;

    while (std::getline(iss, line)) {
        ++line_no;
        if (line_no == 1 && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        // Strip inline comments starting with ';' or '#'
        if (const auto pos = line.find_first_of(";#"); pos != std::string::npos) {
            line.resize(pos);
        }
        const auto trimmed = detail::trim(line);
        if (trimmed.empty()) continue;

        if (trimmed.front() == '[' && trimmed.back() == ']') {
            section = detail::to_lower(detail::trim(std::string_view(trimmed).substr(1, trimmed.size() - 2)));
            continue;
        }

        const auto eq = trimmed.find('=');
        if (eq == std::string::npos) {
            cfg.warnings.push_back("Line " + std::to_string(line_no) + ": missing '='");
            continue;
        }
        const auto key = detail::to_lower(detail::trim(std::string_view(trimmed).substr(0, eq)));
        const auto val = detail::trim(std::string_view(trimmed).substr(eq + 1));

        auto invalid = [&](const char* expected) {
            cfg.warnings.push_back("Line " + std::to_string(line_no) + ": invalid value '" + val +
                                   "' for [" + section + "] " + key + " (expected " + expected + ")");
        };

        if (section == "general") {
            if (key == "enabled") {
                if (!detail::parse_bool(val, cfg.enabled)) invalid("0/1");
            } else if (key == "backend") {
                if (!detail::parse_backend_pref(val, cfg.backend)) invalid("Auto|DriverAI|NVOF");
            } else if (key == "mode" || key == "qualitymode") {
                if (!detail::parse_quality_mode(val, cfg.quality_mode)) {
                    invalid("Auto|Quality|Balanced|Performance|UltraPerformance");
                }
            } else {
                cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown key [General] " + key);
            }
        } else if (section == "driverai") {
            if (key == "mode" || key == "qualitymode") {
                if (!detail::parse_quality_mode(val, cfg.quality_mode)) {
                    invalid("Auto|Quality|Balanced|Performance|UltraPerformance");
                }
            } else if (key == "triplebuffering" || key == "forcetriplebuffering") {
                if (!detail::parse_auto_or_bool(val, cfg.force_triple_buffering)) invalid("Auto|0|1");
            } else if (key == "maxframelatency") {
                if (detail::to_lower(val) == "auto") {
                    cfg.max_frame_latency = -1;
                } else if (!detail::parse_int(val, cfg.max_frame_latency, 0, 4)) {
                    invalid("Auto|0..4");
                }
            } else if (key == "enablevulkan") {
                if (!detail::parse_bool(val, cfg.enable_vulkan)) invalid("0/1");
            } else if (key == "enableoverlaytelemetry") {
                if (!detail::parse_auto_or_bool(val, cfg.overlay_telemetry)) invalid("Auto|0|1");
            } else if (key == "allowsm86rewrite") {
                if (!detail::parse_bool(val, cfg.allow_sm86_rewrite)) invalid("0/1");
            } else if (key == "activation") {
                const auto low = detail::to_lower(val);
                if (low == "inprocess") cfg.activation = ActivationMode::InProcess;
                else if (low == "passive") cfg.activation = ActivationMode::Passive;
                else invalid("InProcess|Passive");
            } else if (key == "nvpresentpath") {
                cfg.nvpresent_path = val;
            } else if (key == "flowdivisor" || key == "attnprune" || key == "tracecudasubmissions") {
                // Legacy v0.4 keys silently absorbed
            } else {
                cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown key [DriverAI] " + key);
            }
        } else if (section == "nvof") {
            if (key == "flowresolution") {
                if (!detail::parse_nvof_flow_res(val, cfg.nvof_flow_res)) invalid("Auto|Full|Half");
            } else if (key == "flowquality") {
                if (!detail::parse_nvof_flow_quality(val, cfg.nvof_flow_quality)) invalid("Auto|Slow|Medium|Fast");
            } else if (key == "gpubudgetpercent" || key == "gpubudget") {
                if (detail::to_lower(val) == "auto") {
                    cfg.nvof_gpu_budget_percent = 25;
                } else if (detail::to_lower(val) == "off" || detail::to_lower(val) == "unlimited") {
                    cfg.nvof_gpu_budget_percent = 0;
                } else if (!detail::parse_int(val, cfg.nvof_gpu_budget_percent, 0, 80)) {
                    invalid("0|5..80|Auto");
                }
            } else {
                cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown key [NVOF] " + key);
            }
        } else if (section == "d3d11bridge") {
            if (key == "enabled") {
                if (!detail::parse_bool(val, cfg.d3d11_bridge_enabled)) invalid("0/1");
            } else if (key == "usesharedfence") {
                if (!detail::parse_bool(val, cfg.d3d11_use_shared_fence)) invalid("0/1");
            } else if (key == "allowtearing") {
                if (!detail::parse_bool(val, cfg.d3d11_allow_tearing)) invalid("0/1");
            } else {
                cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown key [D3D11Bridge] " + key);
            }
        } else if (section == "quality" || section == "performance") {
            // Silently absorb legacy advanced sections
        } else if (section == "overlay") {
            if (key == "enabled") {
                if (!detail::parse_bool(val, cfg.hud_enabled)) invalid("0/1");
            } else if (key == "togglekey") {
                if (!detail::parse_vk_key(val, cfg.hud_toggle_vk)) invalid("F1..F12|Home|Insert|None|0x79");
            } else if (key == "cyclemodekey") {
                // Disabled in v0.5.0; keep mode_cycle_vk = 0 without warning legacy configs
            } else if (key == "posx") {
                if (!detail::parse_int(val, cfg.hud_pos_x, 0, 7680)) invalid("0..7680");
            } else if (key == "posy") {
                if (!detail::parse_int(val, cfg.hud_pos_y, 0, 4320)) invalid("0..4320");
            } else if (key == "opacity") {
                if (!detail::parse_int(val, cfg.hud_opacity, 64, 255)) invalid("64..255");
            } else {
                cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown key [Overlay] " + key);
            }
        } else if (section == "logging") {
            if (key == "level") {
                if (!detail::parse_int(val, cfg.log_level, 0, 3)) {
                    invalid("0..3");
                }
            } else if (key == "directory") {
                if (!val.empty()) cfg.log_directory = val;
            } else if (key == "periodicstatsseconds") {
                if (!detail::parse_int(val, cfg.periodic_stats_seconds, 0, 3600)) {
                    invalid("0..3600");
                }
            } else {
                cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown key [Logging] " + key);
            }
        } else {
            cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown section [" + section + "]");
        }
    }
    return cfg;
}

} // namespace fm::config
