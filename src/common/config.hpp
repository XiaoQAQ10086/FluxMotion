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
enum class QualityMode { Parity, Balanced, Performance, UltraPerformance };

inline const char* quality_mode_name(QualityMode m) noexcept {
    switch (m) {
    case QualityMode::Parity:           return "Parity";
    case QualityMode::Balanced:         return "Balanced";
    case QualityMode::Performance:      return "Performance";
    case QualityMode::UltraPerformance: return "UltraPerformance";
    default:                            return "Parity";
    }
}

inline const char* quality_mode_short(QualityMode m) noexcept {
    switch (m) {
    case QualityMode::Parity:           return "Parity";
    case QualityMode::Balanced:         return "Bal75%";
    case QualityMode::Performance:      return "Perf63%";
    case QualityMode::UltraPerformance: return "Ultra50%";
    default:                            return "Parity";
    }
}

struct Config {
    bool enabled = true;
    BackendPreference backend = BackendPreference::Auto;

    // Locked v0.5.0 defaults: 100% Parity AI quality + zero-quality-loss speedups
    QualityMode quality_mode = QualityMode::Parity;
    bool allow_sm86_rewrite = true;
    ActivationMode activation = ActivationMode::InProcess;
    std::string nvpresent_path;
    bool enable_vulkan = true;
    int overlay_telemetry = 1;
    int force_triple_buffering = 0;
    int max_frame_latency = 0;
    float flow_divisor = 0.0f;
    int attn_prune = 0;
    bool trace_cuda_submissions = false;

    // [D3D11Bridge]
    bool d3d11_bridge_enabled = true;
    bool d3d11_use_shared_fence = true;
    bool d3d11_allow_tearing = true;

    // [Overlay]
    bool hud_enabled = true;
    std::uint32_t hud_toggle_vk = 0x79; // VK_F10
    std::uint32_t mode_cycle_vk = 0;    // Disabled in v0.5.0 (Parity locked)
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
        return true;
    }

    [[nodiscard]] bool effective_triple_buffering() const noexcept {
        return false;
    }

    [[nodiscard]] int effective_max_frame_latency() const noexcept {
        return 0;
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
            } else if (key == "backend" || key == "qualitymode") {
                // Locked to Auto + 100% Parity in v0.5.0; silently accept legacy keys
            } else {
                cfg.warnings.push_back("Line " + std::to_string(line_no) + ": unknown key [General] " + key);
            }
        } else if (section == "driverai" || section == "d3d11bridge" || section == "quality" || section == "performance") {
            // Silently ignore legacy advanced tuning sections (Parity & Flip/Bridge defaults locked)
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
