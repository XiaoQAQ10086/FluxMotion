#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/fatbin_rewriter.hpp"

namespace fm::nvp {

struct SectionInfo {
    std::string name;
    std::uint32_t virtual_address = 0;
    std::uint32_t virtual_size = 0;
    std::uint32_t raw_offset = 0;
    std::uint32_t raw_size = 0;
    std::uint32_t characteristics = 0;

    bool is_executable() const noexcept { return (characteristics & 0x20000000u) != 0; }
    bool is_writable() const noexcept { return (characteristics & 0x80000000u) != 0; }
};

struct PeImage {
    std::uint32_t size_of_image = 0;
    std::uint32_t export_dir_rva = 0;
    std::uint32_t export_dir_size = 0;
    std::vector<SectionInfo> sections;
};

struct GateLocation {
    std::uint32_t cmp_imm_rva = 0;     // RVA of immediate byte (0x02 or 0x03) in cmp dword ptr [rcx+14h], imm8
    std::uint32_t setge_rva = 0;       // RVA of SETGE SIL (40 0F 9D C6) or 0F 9D C6
    std::size_t setge_len = 0;         // 3 or 4 bytes
    std::array<std::byte, 4> force_true_bytes{};
    std::uint8_t original_imm = 0;
};

struct CfgLayout {
    std::uint32_t eval_cfg_rva = 0;
    std::uint32_t is_enabled_rva = 0;
    std::uint32_t init_done_off = 0x02;
    std::uint32_t eval_done_off = 0x03;
    std::uint32_t api_mask_off = 0x48;
    std::uint32_t override_off = 0x4C;
    std::uint32_t vk_allow_off = 0x4E;
    std::uint32_t dx11_allow_off = 0x4F;
    std::uint32_t dx12_allow_off = 0x50;
    std::uint32_t sm_enable_off = 0x6C;
    std::uint32_t etw_off = 0x7A;
    std::uint32_t allow_flag_off = 0xE9;
    std::uint32_t enabled_flag_off = 0; // Dynamically decoded (e.g. 0x129D in 621.47, 0x12A5 in 616/617)
    bool dynamic_decoded = false;
};

struct LocatedTargets {
    std::uint32_t init_d3d_rva = 0;
    std::uint32_t init_vulkan_rva = 0;
    std::uint32_t cfg_rva = 0;
    CfgLayout cfg_layout{};
    GateLocation gate{};
    bool valid = false;
    std::string error;
};

struct FatbinInventoryItem {
    std::size_t offset = 0;
    std::uint64_t payload_size = 0;
    fatbin::RewriteStats rewrite_preview;
    bool rewrite_valid = false;
    bool rewrite_modified = false;
};

namespace detail {

template <class T>
inline T read_le(const std::byte* p) noexcept {
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return v;
}

inline bool range_ok(std::size_t off, std::size_t len, std::size_t total) noexcept {
    return off <= total && len <= total - off;
}

inline bool decode_setge_sil(const std::byte* p, std::size_t avail,
                             std::array<std::byte, 4>& force_true, std::size_t& out_len) noexcept {
    force_true.fill(std::byte{0x90});
    if (avail >= 4 && p[0] == std::byte{0x40} && p[1] == std::byte{0x0F} &&
        p[2] == std::byte{0x9D} && p[3] == std::byte{0xC6}) {
        // 40 0F 9D C6 (setge sil) -> 40 B6 01 90 (mov sil, 1; nop)
        force_true = {std::byte{0x40}, std::byte{0xB6}, std::byte{0x01}, std::byte{0x90}};
        out_len = 4;
        return true;
    }
    if (avail >= 4 && p[0] == std::byte{0x40} && p[1] == std::byte{0xB6} &&
        p[2] == std::byte{0x01} && p[3] == std::byte{0x90}) {
        // Already patched (idempotent)
        force_true = {std::byte{0x40}, std::byte{0xB6}, std::byte{0x01}, std::byte{0x90}};
        out_len = 4;
        return true;
    }
    if (avail >= 3 && p[0] == std::byte{0x0F} && p[1] == std::byte{0x9D} && p[2] == std::byte{0xC6}) {
        force_true = {std::byte{0xB6}, std::byte{0x01}, std::byte{0x90}, std::byte{0x90}};
        out_len = 3;
        return true;
    }
    return false;
}

} // namespace detail

inline bool parse_pe64(std::span<const std::byte> data, PeImage& out) {
    out = {};
    if (data.size() < 0x100) return false;
    if (detail::read_le<std::uint16_t>(data.data()) != 0x5A4Du) return false;
    const auto nt = detail::read_le<std::uint32_t>(data.data() + 0x3C);
    if (!detail::range_ok(nt, 24, data.size())) return false;
    if (detail::read_le<std::uint32_t>(data.data() + nt) != 0x00004550u) return false;
    if (detail::read_le<std::uint16_t>(data.data() + nt + 4) != 0x8664u) return false;

    const auto num_sec = detail::read_le<std::uint16_t>(data.data() + nt + 6);
    const auto opt_sz = detail::read_le<std::uint16_t>(data.data() + nt + 20);
    if (num_sec == 0 || num_sec > 96 || opt_sz < 240) return false;

    const std::size_t opt_off = std::size_t(nt) + 24;
    const std::size_t sec_off = opt_off + opt_sz;
    if (!detail::range_ok(opt_off, opt_sz, data.size())) return false;
    if (!detail::range_ok(sec_off, std::size_t(num_sec) * 40, data.size())) return false;
    if (detail::read_le<std::uint16_t>(data.data() + opt_off) != 0x020Bu) return false; // PE32+

    out.size_of_image = detail::read_le<std::uint32_t>(data.data() + opt_off + 56);
    out.export_dir_rva = detail::read_le<std::uint32_t>(data.data() + opt_off + 112);
    out.export_dir_size = detail::read_le<std::uint32_t>(data.data() + opt_off + 116);

    out.sections.reserve(num_sec);
    for (std::uint16_t i = 0; i < num_sec; ++i) {
        const std::byte* s = data.data() + sec_off + std::size_t(i) * 40;
        SectionInfo si;
        std::size_t nlen = 0;
        while (nlen < 8 && s[nlen] != std::byte{0}) ++nlen;
        si.name.assign(reinterpret_cast<const char*>(s), nlen);
        si.virtual_size = detail::read_le<std::uint32_t>(s + 8);
        si.virtual_address = detail::read_le<std::uint32_t>(s + 12);
        si.raw_size = detail::read_le<std::uint32_t>(s + 16);
        si.raw_offset = detail::read_le<std::uint32_t>(s + 20);
        si.characteristics = detail::read_le<std::uint32_t>(s + 36);
        out.sections.push_back(std::move(si));
    }
    return true;
}

inline std::optional<std::size_t> rva_to_offset(const PeImage& pe, std::uint32_t rva, bool is_mapped_image) noexcept {
    if (is_mapped_image) {
        if (rva < pe.size_of_image) return rva;
        return std::nullopt;
    }
    for (const auto& s : pe.sections) {
        const std::uint32_t span = std::min(s.virtual_size, s.raw_size);
        if (rva >= s.virtual_address && (rva - s.virtual_address) < span) {
            return std::size_t(s.raw_offset) + (rva - s.virtual_address);
        }
    }
    return std::nullopt;
}

inline std::uint32_t find_export_rva(const PeImage& pe, std::span<const std::byte> data,
                                     std::string_view symbol, bool is_mapped_image) noexcept {
    if (pe.export_dir_rva == 0 || pe.export_dir_size < 40) return 0;
    const auto exp_off = rva_to_offset(pe, pe.export_dir_rva, is_mapped_image);
    if (!exp_off || !detail::range_ok(*exp_off, 40, data.size())) return 0;

    const std::byte* exp = data.data() + *exp_off;
    const auto num_funcs = detail::read_le<std::uint32_t>(exp + 20);
    const auto num_names = detail::read_le<std::uint32_t>(exp + 24);
    const auto funcs_rva = detail::read_le<std::uint32_t>(exp + 28);
    const auto names_rva = detail::read_le<std::uint32_t>(exp + 32);
    const auto ords_rva  = detail::read_le<std::uint32_t>(exp + 36);
    if (num_names == 0 || num_names > 4096 || num_funcs == 0 || num_funcs > 4096) return 0;

    const auto funcs_off = rva_to_offset(pe, funcs_rva, is_mapped_image);
    const auto names_off = rva_to_offset(pe, names_rva, is_mapped_image);
    const auto ords_off  = rva_to_offset(pe, ords_rva, is_mapped_image);
    if (!funcs_off || !names_off || !ords_off) return 0;
    if (!detail::range_ok(*funcs_off, std::size_t(num_funcs) * 4, data.size()) ||
        !detail::range_ok(*names_off, std::size_t(num_names) * 4, data.size()) ||
        !detail::range_ok(*ords_off,  std::size_t(num_names) * 2, data.size())) {
        return 0;
    }

    for (std::uint32_t i = 0; i < num_names; ++i) {
        const auto name_rva = detail::read_le<std::uint32_t>(data.data() + *names_off + std::size_t(i) * 4);
        const auto name_off = rva_to_offset(pe, name_rva, is_mapped_image);
        if (!name_off || !detail::range_ok(*name_off, symbol.size() + 1, data.size())) continue;
        if (std::memcmp(data.data() + *name_off, symbol.data(), symbol.size()) == 0 &&
            data[*name_off + symbol.size()] == std::byte{0}) {
            const auto ord = detail::read_le<std::uint16_t>(data.data() + *ords_off + std::size_t(i) * 2);
            if (ord >= num_funcs) return 0;
            return detail::read_le<std::uint32_t>(data.data() + *funcs_off + std::size_t(ord) * 4);
        }
    }
    return 0;
}

inline bool rva_in_executable_section(const PeImage& pe, std::uint32_t rva) noexcept {
    for (const auto& s : pe.sections) {
        if (!s.is_executable()) continue;
        if (rva >= s.virtual_address && (rva - s.virtual_address) < s.virtual_size) {
            return true;
        }
    }
    return false;
}

inline bool rva_in_writable_section(const PeImage& pe, std::uint32_t rva, std::uint32_t min_bytes) noexcept {
    for (const auto& s : pe.sections) {
        if (!s.is_writable()) continue;
        const std::uint32_t span = std::max(s.virtual_size, s.raw_size);
        if (rva >= s.virtual_address && (rva - s.virtual_address) <= span &&
            min_bytes <= span - (rva - s.virtual_address)) {
            return true;
        }
    }
    return false;
}

// Dynamically locates NVP_Init_D3D, NVP_Init_Vulkan, cfg struct RVA, and SM architecture gate
// Works on BOTH raw file bytes (is_mapped_image=false) and loaded HMODULE memory (is_mapped_image=true).
inline LocatedTargets locate_targets(std::span<const std::byte> data, bool is_mapped_image) {
    LocatedTargets out;
    PeImage pe;
    if (!parse_pe64(data, pe)) {
        out.error = "Invalid PE64 image";
        return out;
    }

    out.init_d3d_rva = find_export_rva(pe, data, "NVP_Init_D3D", is_mapped_image);
    out.init_vulkan_rva = find_export_rva(pe, data, "NVP_Init_Vulkan", is_mapped_image);
    if (out.init_d3d_rva == 0) {
        out.error = "Export NVP_Init_D3D not found";
        return out;
    }

    // 1. Resolve cfg RVA from NVP_Init_D3D prologue: first `48 8D 0D <disp32>` (lea rcx, [rip+disp32])
    //    pointing into a writable data section with at least 0x12A0 bytes available.
    const auto init_off = rva_to_offset(pe, out.init_d3d_rva, is_mapped_image);
    if (!init_off || !detail::range_ok(*init_off, 96, data.size())) {
        out.error = "NVP_Init_D3D body out of range";
        return out;
    }
    const std::byte* code = data.data() + *init_off;
    for (std::size_t i = 0; i + 7 <= 96; ++i) {
        if (code[i] == std::byte{0x48} && code[i + 1] == std::byte{0x8D} && code[i + 2] == std::byte{0x0D}) {
            const auto disp = detail::read_le<std::int32_t>(code + i + 3);
            const std::int64_t target = std::int64_t(out.init_d3d_rva) + std::int64_t(i + 7) + disp;
            if (target > 0 && target < std::int64_t(pe.size_of_image) &&
                rva_in_writable_section(pe, static_cast<std::uint32_t>(target), 0x12A0u)) {
                out.cfg_rva = static_cast<std::uint32_t>(target);
                break;
            }
        }
    }
    if (out.cfg_rva == 0) {
        out.error = "Failed to resolve cfg struct RVA from NVP_Init_D3D";
        return out;
    }

    // 1b. Dynamically decode NvPresent64's internal cfg struct offsets directly from NVP_Init_D3D's
    //     callees (eval_cfg, is_enabled, is_dx11_allowed, is_dx12_allowed) so older drivers (e.g. R580/591.86)
    //     and future drivers with shifted struct fields work without hardcoded offsets.
    {
        std::vector<std::uint32_t> calls;
        for (std::size_t i = 0; i + 5 <= 96; ++i) {
            if (code[i] == std::byte{0xE8}) {
                const auto rel = detail::read_le<std::int32_t>(code + i + 1);
                const std::int64_t dst = std::int64_t(out.init_d3d_rva) + std::int64_t(i + 5) + rel;
                if (dst > 0 && dst < std::int64_t(pe.size_of_image) &&
                    rva_in_executable_section(pe, static_cast<std::uint32_t>(dst))) {
                    calls.push_back(static_cast<std::uint32_t>(dst));
                }
                i += 4;
                if (calls.size() >= 4) break;
            }
        }

        // Helper: decode single-byte getter `0F B6 41 <disp8>; C3` or `0F B6 81 <disp32>; C3`
        auto decode_byte_getter = [&](std::uint32_t fn_rva, std::uint32_t& out_off) {
            const auto off = rva_to_offset(pe, fn_rva, is_mapped_image);
            if (!off || !detail::range_ok(*off, 10, data.size())) return;
            const std::byte* p = data.data() + *off;
            if (p[0] == std::byte{0x0F} && p[1] == std::byte{0xB6} && p[2] == std::byte{0x41}) {
                out_off = std::to_integer<std::uint8_t>(p[3]);
            } else if (p[0] == std::byte{0x0F} && p[1] == std::byte{0xB6} && p[2] == std::byte{0x81}) {
                const auto d = detail::read_le<std::uint32_t>(p + 3);
                if (d < 0x4000u) out_off = d;
            }
        };

        if (calls.size() >= 3) decode_byte_getter(calls[2], out.cfg_layout.dx11_allow_off);
        if (calls.size() >= 4) decode_byte_getter(calls[3], out.cfg_layout.dx12_allow_off);

        // Decode vk_allow_off dynamically from NVP_Init_Vulkan's first callee (checks `cmp edx, 2` -> `movzx reg, [reg+vk_allow_off]`),
        // with contiguous struct fallback when dx11/dx12 offsets shifted together.
        bool vk_decoded = false;
        if (out.init_vulkan_rva != 0) {
            const auto vk_off = rva_to_offset(pe, out.init_vulkan_rva, is_mapped_image);
            if (vk_off && detail::range_ok(*vk_off, 64, data.size())) {
                const std::byte* vk_code = data.data() + *vk_off;
                for (std::size_t i = 0; i + 5 <= 64; ++i) {
                    if (vk_code[i] == std::byte{0xE8}) {
                        const auto rel = detail::read_le<std::int32_t>(vk_code + i + 1);
                        const std::int64_t dst = std::int64_t(out.init_vulkan_rva) + std::int64_t(i + 5) + rel;
                        if (dst > 0 && dst < std::int64_t(pe.size_of_image) &&
                            rva_in_executable_section(pe, static_cast<std::uint32_t>(dst))) {
                            const auto sub_off = rva_to_offset(pe, static_cast<std::uint32_t>(dst), is_mapped_image);
                            if (sub_off && detail::range_ok(*sub_off, 96, data.size())) {
                                const std::byte* sp = data.data() + *sub_off;
                                for (std::size_t j = 0; j + 16 <= 96; ++j) {
                                    // Match `cmp edx, 2` (83 FA 02) followed within 16 bytes by `movzx reg, byte ptr [reg+disp]`
                                    if (sp[j] == std::byte{0x83} && sp[j + 1] == std::byte{0xFA} && sp[j + 2] == std::byte{0x02}) {
                                        for (std::size_t k = j + 3; k + 7 <= std::min<std::size_t>(96, j + 20); ++k) {
                                            const auto m0 = std::to_integer<std::uint8_t>(sp[k]);
                                            const auto m1 = std::to_integer<std::uint8_t>(sp[k + 1]);
                                            const auto m2 = std::to_integer<std::uint8_t>(sp[k + 2]);
                                            if (m0 == 0x0F && m1 == 0xB6 && (m2 & 0x07) != 4) {
                                                if ((m2 & 0xC0) == 0x40) {
                                                    const auto d = std::to_integer<std::uint8_t>(sp[k + 3]);
                                                    if (d >= 0x20u && d < 0xF0u) {
                                                        out.cfg_layout.vk_allow_off = d;
                                                        vk_decoded = true;
                                                        break;
                                                    }
                                                } else if ((m2 & 0xC0) == 0x80) {
                                                    const auto d = detail::read_le<std::uint32_t>(sp + k + 3);
                                                    if (d >= 0x20u && d < 0x4000u) {
                                                        out.cfg_layout.vk_allow_off = d;
                                                        vk_decoded = true;
                                                        break;
                                                    }
                                                }
                                            }
                                        }
                                        if (vk_decoded) break;
                                    }
                                }
                            }
                        }
                        break;
                    }
                }
            }
        }
        if (!vk_decoded && out.cfg_layout.dx11_allow_off != 0x4Fu &&
            out.cfg_layout.dx11_allow_off > 0 &&
            out.cfg_layout.dx12_allow_off == out.cfg_layout.dx11_allow_off + 1u) {
            out.cfg_layout.vk_allow_off = out.cfg_layout.dx11_allow_off - 1u;
        }

        // Decode is_enabled (call #2): find `lea reg, [rcx + disp32]`, `cmp [rcx + disp32], 0`,
        // `movzx eax, [rcx + disp32]`, or `mov al, [rcx + disp32]`
        if (calls.size() >= 2) {
            out.cfg_layout.is_enabled_rva = calls[1];
            const auto off = rva_to_offset(pe, calls[1], is_mapped_image);
            if (off && detail::range_ok(*off, 48, data.size())) {
                const std::byte* p = data.data() + *off;
                for (std::size_t i = 0; i + 7 <= 48; ++i) {
                    const auto b0 = std::to_integer<std::uint8_t>(p[i]);
                    const auto b1 = std::to_integer<std::uint8_t>(p[i + 1]);
                    const auto b2 = std::to_integer<std::uint8_t>(p[i + 2]);
                    // 48/4C 8D <modrm 80..BF> <disp32> (lea reg, [rcx + disp32])
                    if ((b0 == 0x48 || b0 == 0x4C) && b1 == 0x8D && (b2 & 0xC0) == 0x80 && (b2 & 0x07) != 4) {
                        const auto d = detail::read_le<std::uint32_t>(p + i + 3);
                        if (d >= 0x80u && d < 0x4000u) {
                            out.cfg_layout.enabled_flag_off = d;
                            out.cfg_layout.dynamic_decoded = true;
                            break;
                        }
                    }
                    // 80 <modrm 80..BF> <disp32> 00 (cmp byte ptr [rcx + disp32], 0)
                    if (b0 == 0x80 && (b1 & 0xC0) == 0x80 && (b1 & 0x07) != 4 && p[i + 6] == std::byte{0x00}) {
                        const auto d = detail::read_le<std::uint32_t>(p + i + 2);
                        if (d >= 0x80u && d < 0x4000u) {
                            out.cfg_layout.enabled_flag_off = d;
                            out.cfg_layout.dynamic_decoded = true;
                            break;
                        }
                    }
                    // 0F B6 <modrm 80..BF> <disp32> (movzx reg, byte ptr [rcx + disp32])
                    if (b0 == 0x0F && b1 == 0xB6 && (b2 & 0xC0) == 0x80 && (b2 & 0x07) != 4) {
                        const auto d = detail::read_le<std::uint32_t>(p + i + 3);
                        if (d >= 0x80u && d < 0x4000u) {
                            out.cfg_layout.enabled_flag_off = d;
                            out.cfg_layout.dynamic_decoded = true;
                            break;
                        }
                    }
                    // 8A <modrm 80..BF> <disp32> (mov al, byte ptr [rcx + disp32])
                    if (b0 == 0x8A && (b1 & 0xC0) == 0x80 && (b1 & 0x07) != 4) {
                        const auto d = detail::read_le<std::uint32_t>(p + i + 2);
                        if (d >= 0x80u && d < 0x4000u) {
                            out.cfg_layout.enabled_flag_off = d;
                            out.cfg_layout.dynamic_decoded = true;
                            break;
                        }
                    }
                }
            }
        }

        // Decode eval_cfg (call #1): scan up to 384 bytes for exact field offsets
        if (!calls.empty()) {
            out.cfg_layout.eval_cfg_rva = calls[0];
            const auto off = rva_to_offset(pe, calls[0], is_mapped_image);
            if (off && detail::range_ok(*off, 64, data.size())) {
                const std::size_t scan_len = std::min<std::size_t>(384, data.size() - *off);
                const std::byte* p = data.data() + *off;

                bool found_init_done = false;
                bool found_eval_done = false;
                bool found_sm_enable = false;
                bool found_api_mask = false;
                std::size_t api_mask_pos = 0;

                for (std::size_t i = 0; i + 7 <= scan_len; ++i) {
                    const auto b0 = std::to_integer<std::uint8_t>(p[i]);
                    const auto b1 = std::to_integer<std::uint8_t>(p[i + 1]);
                    const auto b2 = std::to_integer<std::uint8_t>(p[i + 2]);
                    const auto b3 = std::to_integer<std::uint8_t>(p[i + 3]);

                    // Prologue check 1: `cmp byte ptr [reg+disp8], 0` (80 <40..7F> <disp8> 00) -> init_done_off (0x02)
                    if (!found_init_done && i < 32 && b0 == 0x80 && b1 >= 0x40 && b1 <= 0x7F && b3 == 0x00 && b2 > 0 && b2 < 0x10) {
                        out.cfg_layout.init_done_off = b2;
                        found_init_done = true;
                        continue;
                    }
                    // Prologue check 2: `cmp byte ptr [reg+disp8], sil/0` -> eval_done_off (0x03)
                    if (found_init_done && !found_eval_done && i < 64) {
                        if (b0 == 0x40 && b1 == 0x38 && b2 >= 0x40 && b2 <= 0x7F && b3 > 0 && b3 < 0x10) {
                            out.cfg_layout.eval_done_off = b3;
                            found_eval_done = true;
                            continue;
                        }
                        if (b0 == 0x80 && b1 >= 0x40 && b1 <= 0x7F && b3 == 0x00 && b2 > 0 && b2 < 0x10 && b2 != out.cfg_layout.init_done_off) {
                            out.cfg_layout.eval_done_off = b2;
                            found_eval_done = true;
                            continue;
                        }
                    }

                    // Case 0: `cmp dword ptr [rdi/rcx + disp], reg` (39 <40..BF>) or `83 <40..7F> <disp8> 00`
                    if (!found_sm_enable && i >= 32) {
                        if (b0 == 0x39 && (b1 & 0xC0) == 0x40 && (b1 & 0x07) != 4 && b2 >= 0x20 && b2 <= 0xF0) {
                            out.cfg_layout.sm_enable_off = b2;
                            found_sm_enable = true;
                            out.cfg_layout.dynamic_decoded = true;
                            continue;
                        }
                        if (b0 == 0x39 && (b1 & 0xC0) == 0x80 && (b1 & 0x07) != 4) {
                            const auto d = detail::read_le<std::uint32_t>(p + i + 2);
                            if (d >= 0x20u && d < 0x1000u) {
                                out.cfg_layout.sm_enable_off = d;
                                found_sm_enable = true;
                                out.cfg_layout.dynamic_decoded = true;
                                continue;
                            }
                        }
                        if (b0 == 0x83 && (b1 & 0xC0) == 0x40 && (b1 & 0x38) == 0x38 && (b1 & 0x07) != 4 &&
                            b2 >= 0x20 && b2 <= 0xF0 && b3 == 0x00) {
                            out.cfg_layout.sm_enable_off = b2;
                            found_sm_enable = true;
                            out.cfg_layout.dynamic_decoded = true;
                            continue;
                        }
                    }

                    // Case 3: `test dword ptr [rdi/rcx + disp], reg` (85 <40..BF>, NOT preceded by 0F JNE!)
                    if (!found_api_mask && i >= 32 && p[i - 1] != std::byte{0x0F} && b0 == 0x85 && (b1 & 0x07) != 4) {
                        if ((b1 & 0xC0) == 0x40 && b2 >= 0x20 && b2 <= 0xF0) {
                            out.cfg_layout.api_mask_off = b2;
                            found_api_mask = true;
                            api_mask_pos = i;
                            out.cfg_layout.dynamic_decoded = true;
                            continue;
                        }
                        if ((b1 & 0xC0) == 0x80) {
                            const auto d = detail::read_le<std::uint32_t>(p + i + 2);
                            if (d >= 0x20u && d < 0x1000u) {
                                out.cfg_layout.api_mask_off = d;
                                found_api_mask = true;
                                api_mask_pos = i;
                                out.cfg_layout.dynamic_decoded = true;
                                continue;
                            }
                        }
                    }

                    // Immediately after api_mask test: override byte (`40? 38 <40..7F> <disp8>`) & allow_flag (`0F B6 <40..BF> <disp>`)
                    if (found_api_mask && i > api_mask_pos && i <= api_mask_pos + 36) {
                        if (b0 == 0x40 && b1 == 0x38 && (b2 & 0xC0) == 0x40 && (b2 & 0x07) != 4 && b3 >= 0x20 && b3 <= 0xF0) {
                            out.cfg_layout.override_off = b3;
                        } else if (b0 == 0x80 && (b1 & 0xC0) == 0x40 && (b1 & 0x07) != 4 && b3 == 0x00 && b2 >= 0x20 && b2 <= 0xF0) {
                            out.cfg_layout.override_off = b2;
                        }
                        if (b0 == 0x0F && b1 == 0xB6 && (b2 & 0xC0) == 0x80 && (b2 & 0x07) != 4) {
                            const auto d = detail::read_le<std::uint32_t>(p + i + 3);
                            if (d >= 0x40u && d < 0x1000u) {
                                out.cfg_layout.allow_flag_off = d;
                                out.cfg_layout.dynamic_decoded = true;
                            }
                        } else if (b0 == 0x0F && b1 == 0xB6 && (b2 & 0xC0) == 0x40 && (b2 & 0x07) != 4 && b3 >= 0x40) {
                            out.cfg_layout.allow_flag_off = b3;
                            out.cfg_layout.dynamic_decoded = true;
                        } else if (b0 == 0x8A && (b1 & 0xC0) == 0x80 && (b1 & 0x07) != 4) {
                            const auto d = detail::read_le<std::uint32_t>(p + i + 2);
                            if (d >= 0x40u && d < 0x1000u) {
                                out.cfg_layout.allow_flag_off = d;
                                out.cfg_layout.dynamic_decoded = true;
                            }
                        } else if (b0 == 0x8A && (b1 & 0xC0) == 0x40 && (b1 & 0x07) != 4 && b2 >= 0x40) {
                            out.cfg_layout.allow_flag_off = b2;
                            out.cfg_layout.dynamic_decoded = true;
                        }
                    }

                    // Late post-check: `cmp byte ptr [rdi + disp8], 0; je +5; call rel32` -> etw_off (0x7A)
                    if (found_api_mask && i > api_mask_pos + 40 &&
                        b0 == 0x80 && (b1 & 0xC0) == 0x40 && (b1 & 0x07) != 4 &&
                        b2 >= 0x30 && b2 <= 0xF8 && b3 == 0x00 &&
                        p[i + 4] == std::byte{0x74} && p[i + 6] == std::byte{0xE8}) {
                        out.cfg_layout.etw_off = b2;
                    }
                }
            }
        }
    }

    // 2. Locate SM gate dynamically across executable sections:
    //    `83 79 14 (02|03)` (cmp dword ptr [rcx+14h], 2|3) followed within 40 bytes by `SETGE SIL`.
    std::optional<GateLocation> match;
    for (const auto& s : pe.sections) {
        if (!s.is_executable()) continue;
        const std::size_t sec_base = is_mapped_image ? s.virtual_address : s.raw_offset;
        const std::size_t sec_len = is_mapped_image ? s.virtual_size : std::min(s.virtual_size, s.raw_size);
        if (sec_len < 8 || !detail::range_ok(sec_base, sec_len, data.size())) continue;

        const std::byte* base = data.data() + sec_base;
        for (std::size_t i = 0; i + 8 <= sec_len; ++i) {
            if (base[i] != std::byte{0x83} || base[i + 1] != std::byte{0x79} ||
                base[i + 2] != std::byte{0x14} ||
                (base[i + 3] != std::byte{0x02} && base[i + 3] != std::byte{0x03})) {
                continue;
            }
            const std::size_t limit = std::min<std::size_t>(40, sec_len - i);
            for (std::size_t j = 4; j < limit; ++j) {
                GateLocation cand{};
                if (!detail::decode_setge_sil(base + i + j, sec_len - i - j,
                                              cand.force_true_bytes, cand.setge_len)) {
                    continue;
                }
                cand.cmp_imm_rva = s.virtual_address + static_cast<std::uint32_t>(i + 3);
                cand.setge_rva = s.virtual_address + static_cast<std::uint32_t>(i + j);
                cand.original_imm = std::to_integer<std::uint8_t>(base[i + 3]);
                if (match.has_value()) {
                    out.error = "Ambiguous gate signature (multiple matches)";
                    return out;
                }
                match = cand;
                break;
            }
        }
    }
    if (!match.has_value()) {
        out.error = "SM architecture gate signature not found";
        return out;
    }

    out.gate = *match;
    out.valid = true;
    return out;
}

// Scans a PE image (raw file bytes) for all embedded CUDA Fatbins (0xBA55ED50) and tests rewriting each.
inline std::vector<FatbinInventoryItem> scan_fatbins(std::span<const std::byte> data) {
    std::vector<FatbinInventoryItem> items;
    if (data.size() < 32) return items;

    for (std::size_t i = 0; i + 16 <= data.size(); i += 4) {
        if (detail::read_le<std::uint32_t>(data.data() + i) != fatbin::kFatbinMagic) continue;
        if (detail::read_le<std::uint16_t>(data.data() + i + 4) != 1) continue;
        const auto hdr = detail::read_le<std::uint16_t>(data.data() + i + 6);
        const auto payload = detail::read_le<std::uint64_t>(data.data() + i + 8);
        if (hdr != 16 || payload == 0 || payload > 32u * 1024u * 1024u) continue;
        if (!detail::range_ok(i, std::size_t(hdr) + static_cast<std::size_t>(payload), data.size())) continue;

        auto rw = fatbin::rewrite_sm89_to_sm86(data.subspan(i, std::size_t(hdr) + static_cast<std::size_t>(payload)), true);
        if (rw.valid) {
            FatbinInventoryItem item;
            item.offset = i;
            item.payload_size = payload;
            item.rewrite_preview = std::move(rw.stats);
            item.rewrite_valid = rw.valid;
            item.rewrite_modified = rw.modified;
            items.push_back(std::move(item));
            // Advance past this fatbin
            i += ((std::size_t(hdr) + static_cast<std::size_t>(payload)) & ~std::size_t(3u)) - 4;
        }
    }
    return items;
}

} // namespace fm::nvp
