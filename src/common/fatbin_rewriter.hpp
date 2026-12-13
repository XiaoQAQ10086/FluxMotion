#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fm::fatbin {

inline constexpr std::uint32_t kFatbinMagic = 0xBA55ED50u;
inline constexpr std::uint16_t kElfMachineCuda = 190u; // 0xBE
inline constexpr std::uint32_t kShtNote = 7u;
inline constexpr std::uint32_t kShtStrtab = 3u;
inline constexpr std::uint32_t kShtSymtab = 2u;
inline constexpr std::uint32_t kNvidiaArchNoteType = 1000u; // 0x03E8
inline constexpr std::uint64_t kFatbinFlagCompressed = 0x2000ull;

struct RewriteStats {
    std::uint32_t entries = 0;
    std::uint32_t cubins = 0;
    std::uint32_t ptx_entries = 0;
    std::uint32_t sm89_rewritten_v7 = 0;
    std::uint32_t sm89_rewritten_v8 = 0;
    std::uint32_t abi8_notes_patched = 0;
    std::uint32_t fp8_skipped = 0;
    std::uint32_t sm120_untouched = 0;
    std::uint32_t compressed_skipped = 0;
    std::string kernel_name;

    std::uint32_t total_rewritten() const noexcept {
        return sm89_rewritten_v7 + sm89_rewritten_v8;
    }
};

struct RewrittenImage {
    std::vector<std::byte> bytes;
    RewriteStats stats;
    bool valid = false;
    bool modified = false;
};

namespace detail {

template <class T>
inline T read_le(const std::byte* p) noexcept {
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return v;
}

template <class T>
inline void write_le(std::byte* p, T v) noexcept {
    std::memcpy(p, &v, sizeof(T));
}

inline bool range_ok(std::size_t off, std::size_t len, std::size_t total) noexcept {
    return off <= total && len <= total - off;
}

inline std::string read_cstr(const std::byte* base, std::size_t max_len) {
    std::size_t n = 0;
    while (n < max_len && base[n] != std::byte{0}) ++n;
    return std::string(reinterpret_cast<const char*>(base), n);
}

inline bool is_known_sm_kernel_prefix(std::string_view name) noexcept {
    return name == "depth_to_space" || name == "downscale_kernel" ||
           name == "warp_coarse_kernel" || name == "main_kernel" ||
           name.starts_with("attn") || name.starts_with("conv");
}

struct ElfInspection {
    bool valid_cuda_elf64 = false;
    std::uint8_t abi_version = 0;
    bool is_fp8 = false;
    std::string primary_kernel;
};

inline ElfInspection inspect_cuda_elf(std::span<const std::byte> elf) {
    ElfInspection info;
    if (elf.size() < 64) return info;
    if (std::memcmp(elf.data(), "\x7F" "ELF", 4) != 0) return info;
    if (elf[4] != std::byte{2} || elf[5] != std::byte{1}) return info; // 64-bit little-endian
    if (read_le<std::uint16_t>(elf.data() + 18) != kElfMachineCuda) return info;
    if (read_le<std::uint16_t>(elf.data() + 52) != 64) return info;

    info.valid_cuda_elf64 = true;
    info.abi_version = std::to_integer<std::uint8_t>(elf[8]);

    const auto shoff = read_le<std::uint64_t>(elf.data() + 40);
    const auto shentsize = read_le<std::uint16_t>(elf.data() + 58);
    const auto shnum = read_le<std::uint16_t>(elf.data() + 60);
    const auto shstrndx = read_le<std::uint16_t>(elf.data() + 62);
    if (shentsize < 64 || shnum == 0 || shnum > 512 || shstrndx >= shnum) return info;
    if (!range_ok(static_cast<std::size_t>(shoff), std::size_t(shentsize) * shnum, elf.size())) return info;

    const std::byte* shstr_hdr = elf.data() + shoff + std::size_t(shstrndx) * shentsize;
    const auto shstr_off = read_le<std::uint64_t>(shstr_hdr + 24);
    const auto shstr_sz = read_le<std::uint64_t>(shstr_hdr + 32);
    if (!range_ok(static_cast<std::size_t>(shstr_off), static_cast<std::size_t>(shstr_sz), elf.size())) return info;

    // Inspect .strtab and section names to extract kernel name and accurately detect _fp8 modules
    for (std::uint16_t i = 0; i < shnum; ++i) {
        const std::byte* sh = elf.data() + shoff + std::size_t(i) * shentsize;
        const auto name_idx = read_le<std::uint32_t>(sh + 0);
        const auto sh_type = read_le<std::uint32_t>(sh + 4);
        const auto sec_off = read_le<std::uint64_t>(sh + 24);
        const auto sec_sz = read_le<std::uint64_t>(sh + 32);

        if (name_idx < shstr_sz) {
            const auto sname = read_cstr(elf.data() + shstr_off + name_idx, static_cast<std::size_t>(shstr_sz - name_idx));
            if (sname.starts_with(".text.")) {
                const auto kname = sname.substr(6);
                if (kname.find("_fp8") != std::string::npos || kname.find("fp8") != std::string::npos) {
                    info.is_fp8 = true;
                }
                if (info.primary_kernel.empty() || is_known_sm_kernel_prefix(kname)) {
                    info.primary_kernel = kname;
                }
            }
        }

        if (sh_type == kShtStrtab && i != shstrndx &&
            range_ok(static_cast<std::size_t>(sec_off), static_cast<std::size_t>(sec_sz), elf.size())) {
            const std::byte* p = elf.data() + sec_off;
            std::size_t pos = 0;
            while (pos < sec_sz) {
                const auto sym = read_cstr(p + pos, static_cast<std::size_t>(sec_sz - pos));
                if (!sym.empty()) {
                    if (sym.find("_fp8") != std::string::npos) {
                        info.is_fp8 = true;
                    }
                    if (info.primary_kernel.empty() && is_known_sm_kernel_prefix(sym)) {
                        info.primary_kernel = sym;
                    }
                }
                pos += sym.size() + 1;
            }
        }
    }
    return info;
}

// Patches NVIDIA ELF ABI v8 SHT_NOTE architecture record:
//   n_namesz=12 ("NVIDIA Corp\0"), n_descsz>=4, n_type=1000 (0x3E8),
//   desc[0..3] = {0x02, 0x00, 0x59, 0x00} -> {0x02, 0x00, 0x56, 0x00}
inline std::uint32_t patch_abi8_notes(std::span<std::byte> elf, std::uint8_t from_sm, std::uint8_t to_sm) {
    if (elf.size() < 64) return 0;
    const auto shoff = read_le<std::uint64_t>(elf.data() + 40);
    const auto shentsize = read_le<std::uint16_t>(elf.data() + 58);
    const auto shnum = read_le<std::uint16_t>(elf.data() + 60);
    if (shentsize < 64 || shnum == 0 || shnum > 512) return 0;
    if (!range_ok(static_cast<std::size_t>(shoff), std::size_t(shentsize) * shnum, elf.size())) return 0;

    std::uint32_t patched = 0;
    for (std::uint16_t i = 0; i < shnum; ++i) {
        const std::byte* sh = elf.data() + shoff + std::size_t(i) * shentsize;
        const auto sh_type = read_le<std::uint32_t>(sh + 4);
        if (sh_type != kShtNote) continue;

        const auto sec_off = read_le<std::uint64_t>(sh + 24);
        const auto sec_sz = read_le<std::uint64_t>(sh + 32);
        if (!range_ok(static_cast<std::size_t>(sec_off), static_cast<std::size_t>(sec_sz), elf.size())) continue;

        std::size_t pos = 0;
        while (pos + 12 <= sec_sz) {
            std::byte* nh = elf.data() + sec_off + pos;
            const auto namesz = read_le<std::uint32_t>(nh + 0);
            const auto descsz = read_le<std::uint32_t>(nh + 4);
            const auto ntype  = read_le<std::uint32_t>(nh + 8);
            const std::size_t name_aligned = (std::size_t(namesz) + 3u) & ~std::size_t(3u);
            const std::size_t desc_aligned = (std::size_t(descsz) + 3u) & ~std::size_t(3u);
            if (!range_ok(pos + 12, name_aligned, static_cast<std::size_t>(sec_sz)) ||
                !range_ok(pos + 12 + name_aligned, desc_aligned, static_cast<std::size_t>(sec_sz))) {
                break;
            }
            if (ntype == kNvidiaArchNoteType && namesz == 12 && descsz >= 4 &&
                std::memcmp(nh + 12, "NVIDIA Corp\0", 12) == 0) {
                std::byte* desc = nh + 12 + name_aligned;
                if (desc[0] == std::byte{0x02} && desc[1] == std::byte{0x00} &&
                    desc[2] == std::byte{from_sm} && desc[3] == std::byte{0x00}) {
                    desc[2] = std::byte{to_sm};
                    ++patched;
                }
            }
            const std::size_t step = 12 + name_aligned + desc_aligned;
            if (step == 0) break;
            pos += step;
        }
    }
    return patched;
}

} // namespace detail

// Rewrites an entire NVIDIA CUDA Fatbin container (0xBA55ED50) in memory:
//   - Converts non-FP8 uncompressed SM 8.9 (0x59) CUDA ELF64 cubins -> SM 8.6 (0x56)
//   - Supports BOTH ELF ABI v7 (e_flags 0x00590559 -> 0x00560556)
//     AND ELF ABI v8 (e_flags 0x06005904 -> 0x06005604 + SHT_NOTE type 1000)
//   - Intentionally skips all _fp8 modules and leaves SM 120 / PTX untouched.
inline RewrittenImage rewrite_sm89_to_sm86(std::span<const std::byte> input, bool skip_fp8 = true) {
    RewrittenImage out;
    if (input.size() < 16) return out;
    if (detail::read_le<std::uint32_t>(input.data()) != kFatbinMagic) return out;
    if (detail::read_le<std::uint16_t>(input.data() + 4) != 1) return out;

    const auto header_size = detail::read_le<std::uint16_t>(input.data() + 6);
    const auto payload_size = detail::read_le<std::uint64_t>(input.data() + 8);
    if (header_size < 16 || header_size > 256 || header_size > input.size()) return out;
    if (payload_size == 0 || payload_size > 64u * 1024u * 1024u || payload_size > input.size() - header_size) return out;

    const std::size_t total = std::size_t(header_size) + static_cast<std::size_t>(payload_size);
    out.bytes.assign(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(total));

    std::size_t pos = header_size;
    while (pos < total) {
        if (total - pos < 48) return {};
        std::byte* e = out.bytes.data() + pos;
        const auto kind = detail::read_le<std::uint16_t>(e + 0);
        const auto version = detail::read_le<std::uint16_t>(e + 2);
        const auto entry_hdr_size = detail::read_le<std::uint32_t>(e + 4);
        const auto data_size = detail::read_le<std::uint64_t>(e + 8);
        const auto arch = detail::read_le<std::uint32_t>(e + 28);
        const auto flags = detail::read_le<std::uint64_t>(e + 40);

        if (version != 0x0101u || entry_hdr_size < 48 || entry_hdr_size > 1024) return {};
        if (!detail::range_ok(pos, entry_hdr_size, total)) return {};
        if (!detail::range_ok(pos + entry_hdr_size, static_cast<std::size_t>(data_size), total)) return {};

        ++out.stats.entries;
        if (kind == 1) ++out.stats.ptx_entries;
        if (kind == 2) ++out.stats.cubins;
        if (arch == 120) ++out.stats.sm120_untouched;

        if (kind == 2 && arch == 89) {
            if ((flags & kFatbinFlagCompressed) != 0) {
                ++out.stats.compressed_skipped;
            } else {
                std::span<std::byte> elf_span(e + entry_hdr_size, static_cast<std::size_t>(data_size));
                const auto elf_info = detail::inspect_cuda_elf(elf_span);
                if (out.stats.kernel_name.empty() && !elf_info.primary_kernel.empty()) {
                    out.stats.kernel_name = elf_info.primary_kernel;
                }
                if (elf_info.valid_cuda_elf64) {
                    if (skip_fp8 && elf_info.is_fp8) {
                        ++out.stats.fp8_skipped;
                    } else {
                        const auto e_flags = detail::read_le<std::uint32_t>(elf_span.data() + 48);
                        if (elf_info.abi_version >= 8 && ((e_flags >> 8) & 0xFFu) == 89u) {
                            // ELF ABI v8: SM stored in e_flags bits [15:8] + SHT_NOTE type 1000
                            const auto new_flags = (e_flags & ~0x0000FF00u) | (86u << 8);
                            detail::write_le<std::uint32_t>(e + 28, 86u);
                            detail::write_le<std::uint32_t>(elf_span.data() + 48, new_flags);
                            const auto n = detail::patch_abi8_notes(elf_span, 89u, 86u);
                            out.stats.abi8_notes_patched += n;
                            ++out.stats.sm89_rewritten_v8;
                            out.modified = true;
                        } else if ((e_flags & 0xFFu) == 89u && ((e_flags >> 16) & 0xFFu) == 89u) {
                            // ELF ABI v7: SM stored in e_flags bits [7:0] and [23:16]
                            const auto new_flags = (e_flags & ~0x00FF00FFu) | 0x00560056u;
                            detail::write_le<std::uint32_t>(e + 28, 86u);
                            detail::write_le<std::uint32_t>(elf_span.data() + 48, new_flags);
                            ++out.stats.sm89_rewritten_v7;
                            out.modified = true;
                        }
                    }
                }
            }
        }

        const std::size_t end_entry = pos + entry_hdr_size + static_cast<std::size_t>(data_size);
        const std::size_t next = (end_entry + 7u) & ~std::size_t(7u);
        if (next <= pos || next > total) {
            if (end_entry == total) break;
            return {};
        }
        pos = next;
    }

    out.valid = (out.stats.entries > 0);
    return out;
}

} // namespace fm::fatbin
