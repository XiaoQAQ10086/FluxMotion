#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "backends/nvof/nvof_policy.hpp"
#include "common/abi.hpp"
#include "common/config.hpp"
#include "common/fatbin_rewriter.hpp"
#include "common/nvp_locator.hpp"
#include "common/vtable_hook.hpp"

namespace {

int g_failures = 0;

#define EXPECT_TRUE(expr)                                                                 \
    do {                                                                                  \
        if (!(expr)) {                                                                    \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " #expr "\n";  \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

#define EXPECT_EQ(a, b)                                                                   \
    do {                                                                                  \
        const auto _va = (a);                                                             \
        const auto _vb = (b);                                                             \
        if (!(_va == _vb)) {                                                              \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " #a " != " #b \
                      << " (" << _va << " vs " << _vb << ")\n";                           \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

template <class T>
void write_le(std::vector<std::byte>& buf, std::size_t off, T v) {
    if (off + sizeof(T) > buf.size()) buf.resize(off + sizeof(T), std::byte{0});
    std::memcpy(buf.data() + off, &v, sizeof(T));
}

// Helper to synthesize a minimal valid CUDA ELF64 cubin (ABI v7 or v8) inside a Fatbin container
std::vector<std::byte> make_synthetic_fatbin(std::uint8_t abi_ver, std::uint32_t arch,
                                             std::uint32_t e_flags, const std::string& kernel_name,
                                             bool include_abi8_note) {
    // Build minimal ELF64: header (64B) + shstrtab + strtab + optional SHT_NOTE + section headers
    std::vector<std::byte> elf(64, std::byte{0});
    elf[0] = std::byte{0x7F}; elf[1] = std::byte{'E'}; elf[2] = std::byte{'L'}; elf[3] = std::byte{'F'};
    elf[4] = std::byte{2}; elf[5] = std::byte{1}; elf[6] = std::byte{1}; elf[7] = std::byte{51};
    elf[8] = std::byte{abi_ver};
    write_le<std::uint16_t>(elf, 16, 2);
    write_le<std::uint16_t>(elf, 18, fm::fatbin::kElfMachineCuda);
    write_le<std::uint32_t>(elf, 48, e_flags);
    write_le<std::uint16_t>(elf, 52, 64);
    write_le<std::uint16_t>(elf, 58, 64); // e_shentsize

    // Section 1: .shstrtab
    const std::string text_sec = ".text." + kernel_name;
    std::string shstrtab;
    shstrtab.push_back('\0');
    const std::uint32_t shstr_name = static_cast<std::uint32_t>(shstrtab.size());
    shstrtab += ".shstrtab"; shstrtab.push_back('\0');
    const std::uint32_t strtab_name = static_cast<std::uint32_t>(shstrtab.size());
    shstrtab += ".strtab"; shstrtab.push_back('\0');
    const std::uint32_t text_name = static_cast<std::uint32_t>(shstrtab.size());
    shstrtab += text_sec; shstrtab.push_back('\0');
    const std::uint32_t note_name = static_cast<std::uint32_t>(shstrtab.size());
    shstrtab += ".note.nv.arch"; shstrtab.push_back('\0');

    const std::size_t shstr_off = elf.size();
    elf.insert(elf.end(), reinterpret_cast<const std::byte*>(shstrtab.data()),
               reinterpret_cast<const std::byte*>(shstrtab.data() + shstrtab.size()));

    // Section 2: .strtab
    std::string strtab;
    strtab.push_back('\0');
    strtab += kernel_name;
    strtab.push_back('\0');
    const std::size_t strtab_off = elf.size();
    elf.insert(elf.end(), reinterpret_cast<const std::byte*>(strtab.data()),
               reinterpret_cast<const std::byte*>(strtab.data() + strtab.size()));

    // Optional Section 4: SHT_NOTE (NVIDIA Corp, type 1000)
    while (elf.size() % 4 != 0) elf.push_back(std::byte{0});
    const std::size_t note_off = elf.size();
    if (include_abi8_note) {
        write_le<std::uint32_t>(elf, note_off + 0, 12);
        write_le<std::uint32_t>(elf, note_off + 4, 8);
        write_le<std::uint32_t>(elf, note_off + 8, fm::fatbin::kNvidiaArchNoteType);
        const char corp[12] = "NVIDIA Corp";
        elf.resize(note_off + 32, std::byte{0});
        std::memcpy(elf.data() + note_off + 12, corp, 12);
        elf[note_off + 24] = std::byte{0x02};
        elf[note_off + 25] = std::byte{0x00};
        elf[note_off + 26] = std::byte{static_cast<std::uint8_t>(arch)};
        elf[note_off + 27] = std::byte{0x00};
        elf[note_off + 28] = std::byte{0x86};
    }

    while (elf.size() % 8 != 0) elf.push_back(std::byte{0});
    const std::size_t shoff = elf.size();
    const std::uint16_t shnum = include_abi8_note ? 5 : 4;
    elf.resize(shoff + std::size_t(shnum) * 64, std::byte{0});

    // sh[1]: .shstrtab
    write_le<std::uint32_t>(elf, shoff + 1 * 64 + 0, shstr_name);
    write_le<std::uint32_t>(elf, shoff + 1 * 64 + 4, 3);
    write_le<std::uint64_t>(elf, shoff + 1 * 64 + 24, shstr_off);
    write_le<std::uint64_t>(elf, shoff + 1 * 64 + 32, shstrtab.size());
    // sh[2]: .strtab
    write_le<std::uint32_t>(elf, shoff + 2 * 64 + 0, strtab_name);
    write_le<std::uint32_t>(elf, shoff + 2 * 64 + 4, 3);
    write_le<std::uint64_t>(elf, shoff + 2 * 64 + 24, strtab_off);
    write_le<std::uint64_t>(elf, shoff + 2 * 64 + 32, strtab.size());
    // sh[3]: .text.<kernel>
    write_le<std::uint32_t>(elf, shoff + 3 * 64 + 0, text_name);
    write_le<std::uint32_t>(elf, shoff + 3 * 64 + 4, 1);
    // sh[4]: SHT_NOTE
    if (include_abi8_note) {
        write_le<std::uint32_t>(elf, shoff + 4 * 64 + 0, note_name);
        write_le<std::uint32_t>(elf, shoff + 4 * 64 + 4, fm::fatbin::kShtNote);
        write_le<std::uint64_t>(elf, shoff + 4 * 64 + 24, note_off);
        write_le<std::uint64_t>(elf, shoff + 4 * 64 + 32, 32);
    }

    write_le<std::uint64_t>(elf, 40, shoff);
    write_le<std::uint16_t>(elf, 60, shnum);
    write_le<std::uint16_t>(elf, 62, 1); // shstrndx

    // Wrap in Fatbin header (16B) + Entry header (64B)
    while (elf.size() % 8 != 0) elf.push_back(std::byte{0});
    const std::size_t entry_hdr = 64;
    const std::size_t payload = entry_hdr + elf.size();
    std::vector<std::byte> fb(16 + payload, std::byte{0});
    write_le<std::uint32_t>(fb, 0, fm::fatbin::kFatbinMagic);
    write_le<std::uint16_t>(fb, 4, 1);
    write_le<std::uint16_t>(fb, 6, 16);
    write_le<std::uint64_t>(fb, 8, payload);

    write_le<std::uint16_t>(fb, 16 + 0, 2);      // kind = ELF
    write_le<std::uint16_t>(fb, 16 + 2, 0x0101); // version
    write_le<std::uint32_t>(fb, 16 + 4, static_cast<std::uint32_t>(entry_hdr));
    write_le<std::uint64_t>(fb, 16 + 8, elf.size());
    write_le<std::uint32_t>(fb, 16 + 28, arch);
    std::memcpy(fb.data() + 16 + entry_hdr, elf.data(), elf.size());
    return fb;
}

void test_config_parser() {
    const char* sample = R"(
; comment
[General]
Enabled=1
Backend=DriverAI
Mode=Performance

[DriverAI]
TripleBuffering=1
MaxFrameLatency=2
AllowSM86Rewrite=1
Activation=InProcess
EnableVulkan=1
EnableOverlayTelemetry=Auto
TraceCudaSubmissions=0

[NVOF]
FlowResolution=Half
FlowQuality=Fast
GpuBudgetPercent=30

[D3D11Bridge]
Enabled=1
UseSharedFence=1
AllowTearing=0

[Overlay]
Enabled=1
ToggleKey=F9
PosX=24
PosY=32
Opacity=200

[Logging]
Level=3
Directory=fluxmotion\logs
PeriodicStatsSeconds=15
)";
    const auto cfg = fm::config::parse_ini_text(sample);
    EXPECT_TRUE(cfg.warnings.empty());
    EXPECT_TRUE(cfg.enabled);
    EXPECT_TRUE(cfg.backend == fm::config::BackendPreference::DriverAI);
    EXPECT_TRUE(cfg.quality_mode == fm::config::QualityMode::Performance);
    EXPECT_TRUE(cfg.effective_overlay_telemetry());
    EXPECT_TRUE(cfg.effective_triple_buffering());
    EXPECT_EQ(cfg.effective_max_frame_latency(), 2);
    EXPECT_TRUE(cfg.nvof_flow_res == fm::config::NvofFlowResolution::Half);
    EXPECT_TRUE(cfg.nvof_flow_quality == fm::config::NvofFlowQuality::Fast);
    EXPECT_EQ(cfg.nvof_gpu_budget_percent, 30);
    EXPECT_TRUE(cfg.enable_vulkan);
    EXPECT_TRUE(cfg.allow_sm86_rewrite);
    EXPECT_TRUE(cfg.activation == fm::config::ActivationMode::InProcess);
    EXPECT_TRUE(cfg.d3d11_bridge_enabled);
    EXPECT_TRUE(cfg.d3d11_use_shared_fence);
    EXPECT_TRUE(!cfg.d3d11_allow_tearing);
    EXPECT_TRUE(cfg.hud_enabled);
    EXPECT_EQ(cfg.hud_toggle_vk, 0x78u); // VK_F9
    EXPECT_EQ(cfg.hud_pos_x, 24);
    EXPECT_EQ(cfg.hud_pos_y, 32);
    EXPECT_EQ(cfg.hud_opacity, 200);
    EXPECT_EQ(cfg.log_level, 3);
    EXPECT_EQ(cfg.periodic_stats_seconds, 15);

    // Default Auto mode enables safe triple-buffering while preserving native frame latency
    const auto default_cfg = fm::config::parse_ini_text("[General]\nEnabled=1\n");
    EXPECT_TRUE(default_cfg.warnings.empty());
    EXPECT_TRUE(default_cfg.backend == fm::config::BackendPreference::Auto);
    EXPECT_TRUE(default_cfg.quality_mode == fm::config::QualityMode::Auto);
    EXPECT_TRUE(default_cfg.effective_triple_buffering());
    EXPECT_EQ(default_cfg.effective_max_frame_latency(), 0);
    EXPECT_TRUE(default_cfg.effective_overlay_telemetry());

    // Quality (Parity) mode keeps swapchain buffer count untouched for minimum latency
    const auto qual_cfg = fm::config::parse_ini_text("[General]\nMode=Quality\n");
    EXPECT_TRUE(qual_cfg.warnings.empty());
    EXPECT_TRUE(qual_cfg.quality_mode == fm::config::QualityMode::Parity);
    EXPECT_TRUE(!qual_cfg.effective_triple_buffering());
    EXPECT_EQ(qual_cfg.effective_max_frame_latency(), 0);

    const auto bad = fm::config::parse_ini_text(
        "[General]\nEnabled=maybe\nUnknownKey=1\n[Overlay]\nOpacity=999\n");
    EXPECT_EQ(bad.warnings.size(), std::size_t{3});

    // Legacy v0.4 INI keys are accepted without warnings
    const auto legacy_cfg = fm::config::parse_ini_text(
        "[General]\nBackend=NVOF\n[DriverAI]\nQualityMode=UltraPerformance\nFlowDivisor=5.0\nAttnPrune=2\n[D3D11Bridge]\nAllowTearing=0\n[Overlay]\nCycleModeKey=F11\n");
    EXPECT_TRUE(legacy_cfg.warnings.empty());
    EXPECT_TRUE(legacy_cfg.backend == fm::config::BackendPreference::NVOF);
    EXPECT_TRUE(legacy_cfg.quality_mode == fm::config::QualityMode::UltraPerformance);
    EXPECT_EQ(legacy_cfg.effective_max_frame_latency(), 3);
    EXPECT_EQ(legacy_cfg.mode_cycle_vk, 0u);
    std::cout << "[PASS] test_config_parser\n";
}

void test_nvof_adaptive_policy() {
    using namespace fm::nvof;

    // 1. Half-resolution flow geometry & exact pixel mapping
    const auto d2k = compute_flow_dims(2560, 1440, true, 4);
    EXPECT_TRUE(d2k.half_res);
    EXPECT_EQ(d2k.of_width, 1280u);
    EXPECT_EQ(d2k.of_height, 720u);
    EXPECT_EQ(d2k.grid_width, 320u);
    EXPECT_EQ(d2k.grid_height, 180u);
    EXPECT_TRUE(d2k.flow_block_x > 7.99f && d2k.flow_block_x < 8.01f);
    EXPECT_TRUE(d2k.flow_scale_x > 0.0624f && d2k.flow_scale_x < 0.0626f);

    // Odd resolution 1366x768 rounds up to even OFA input 684x384 with exact aspect-preserving scale
    const auto dodd = compute_flow_dims(1366, 768, true, 4);
    EXPECT_TRUE(dodd.half_res);
    EXPECT_EQ(dodd.of_width, 684u);
    EXPECT_EQ(dodd.of_height, 384u);
    EXPECT_TRUE(dodd.flow_block_x > 7.98f && dodd.flow_block_x < 8.00f);

    // Tiny windows stay full-res
    const auto dtiny = compute_flow_dims(480, 360, true, 4);
    EXPECT_TRUE(!dtiny.half_res);
    EXPECT_EQ(dtiny.of_width, 480u);

    // 2. Resolution-aware initial profile selection
    fm::config::Config auto_cfg;
    EXPECT_TRUE(choose_initial_profile(auto_cfg, 1920, 1080) == NvofProfile::FullFast);
    EXPECT_TRUE(choose_initial_profile(auto_cfg, 2560, 1440) == NvofProfile::HalfMed);
    EXPECT_TRUE(choose_initial_profile(auto_cfg, 3840, 2160) == NvofProfile::HalfMed);

    fm::config::Config perf_cfg;
    perf_cfg.quality_mode = fm::config::QualityMode::Performance;
    EXPECT_TRUE(choose_initial_profile(perf_cfg, 1920, 1080) == NvofProfile::HalfFast);
    EXPECT_TRUE(!is_adaptive_enabled(perf_cfg));

    // 3. Budget controller steps down when GPU cost exceeds budget (after warmup + min samples + cooldown)
    NvofBudgetController ctrl;
    ctrl.configure(auto_cfg, 2560, 1440, 0.0);
    EXPECT_TRUE(ctrl.current() == NvofProfile::HalfMed);
    EXPECT_TRUE(ctrl.adaptive());

    bool switched = false;
    for (int i = 0; i < 30; ++i) {
        // 5.5ms GPU cost on 12ms frame (budget = 25% of 12ms = 3.0ms -> clearly over budget)
        if (ctrl.observe(5.5, 12.0, 1.0 + i * 0.5)) {
            switched = true;
            break;
        }
    }
    EXPECT_TRUE(switched);
    EXPECT_TRUE(ctrl.current() == NvofProfile::HalfFast);

    // 4. Budget controller at 1080p low-FPS with plentiful headroom upgrades FullFast -> FullMed
    NvofBudgetController ctrl1080;
    ctrl1080.configure(auto_cfg, 1920, 1080, 0.0);
    EXPECT_TRUE(ctrl1080.current() == NvofProfile::FullFast);
    bool upgraded = false;
    for (int i = 0; i < 30; ++i) {
        // 1.5ms GPU cost on 25ms (40 FPS) frame (budget = 5.5ms cap -> 1.5ms < 50% -> upgrade to FullMed)
        if (ctrl1080.observe(1.5, 25.0, 1.0 + i * 0.5)) {
            upgraded = true;
            break;
        }
    }
    EXPECT_TRUE(upgraded);
    EXPECT_TRUE(ctrl1080.current() == NvofProfile::FullMed);

    std::cout << "[PASS] test_nvof_adaptive_policy\n";
}

void test_fatbin_abi_v7_and_v8() {
    // 1. ABI v7 non-FP8
    auto fb7 = make_synthetic_fatbin(7, 89, 0x00590559u, "conv1", false);
    auto rw7 = fm::fatbin::rewrite_sm89_to_sm86(fb7);
    EXPECT_TRUE(rw7.valid);
    EXPECT_TRUE(rw7.modified);
    EXPECT_EQ(rw7.stats.sm89_rewritten_v7, 1u);
    EXPECT_EQ(rw7.stats.sm89_rewritten_v8, 0u);
    EXPECT_EQ(rw7.stats.kernel_name, std::string("conv1"));
    EXPECT_EQ(fm::fatbin::detail::read_le<std::uint32_t>(rw7.bytes.data() + 16 + 28), 86u);
    EXPECT_EQ(fm::fatbin::detail::read_le<std::uint32_t>(rw7.bytes.data() + 16 + 64 + 48), 0x00560556u);

    // 2. ABI v8 non-FP8 + SHT_NOTE
    auto fb8 = make_synthetic_fatbin(8, 89, 0x06005904u, "attn1", true);
    auto rw8 = fm::fatbin::rewrite_sm89_to_sm86(fb8);
    EXPECT_TRUE(rw8.valid);
    EXPECT_TRUE(rw8.modified);
    EXPECT_EQ(rw8.stats.sm89_rewritten_v8, 1u);
    EXPECT_EQ(rw8.stats.abi8_notes_patched, 1u);
    EXPECT_EQ(rw8.stats.kernel_name, std::string("attn1"));
    EXPECT_EQ(fm::fatbin::detail::read_le<std::uint32_t>(rw8.bytes.data() + 16 + 28), 86u);
    EXPECT_EQ(fm::fatbin::detail::read_le<std::uint32_t>(rw8.bytes.data() + 16 + 64 + 48), 0x06005604u);

    // 3. ABI v8 FP8 module MUST be skipped!
    auto fp8 = make_synthetic_fatbin(8, 89, 0x06005904u, "attn1_fp8", true);
    auto rw_fp8 = fm::fatbin::rewrite_sm89_to_sm86(fp8, true);
    EXPECT_TRUE(rw_fp8.valid);
    EXPECT_TRUE(!rw_fp8.modified);
    EXPECT_EQ(rw_fp8.stats.fp8_skipped, 1u);
    EXPECT_EQ(rw_fp8.stats.total_rewritten(), 0u);
    EXPECT_EQ(fm::fatbin::detail::read_le<std::uint32_t>(rw_fp8.bytes.data() + 16 + 28), 89u);

    std::cout << "[PASS] test_fatbin_abi_v7_and_v8\n";
}

void test_live_driver_62147_readonly() {
    namespace fs = std::filesystem;
    const fs::path driver_store = L"C:\\Windows\\System32\\DriverStore\\FileRepository";
    if (!fs::exists(driver_store)) {
        std::cout << "[SKIP] DriverStore not present\n";
        return;
    }

    fs::path newest_nvp;
    fs::file_time_type newest_time{};
    for (const auto& entry : fs::directory_iterator(driver_store)) {
        if (!entry.is_directory()) continue;
        const auto name = entry.path().filename().wstring();
        if (name.rfind(L"nv", 0) != 0) continue;
        const auto cand = entry.path() / L"NvPresent64.dll";
        if (!fs::exists(cand)) continue;
        const auto t = fs::last_write_time(cand);
        if (newest_nvp.empty() || t > newest_time) {
            newest_nvp = cand;
            newest_time = t;
        }
    }
    if (newest_nvp.empty()) {
        std::cout << "[SKIP] No NvPresent64.dll found in DriverStore\n";
        return;
    }

    std::ifstream in(newest_nvp, std::ios::binary);
    EXPECT_TRUE(in.good());
    std::vector<std::byte> bytes;
    in.seekg(0, std::ios::end);
    const auto sz = static_cast<std::size_t>(in.tellg());
    in.seekg(0, std::ios::beg);
    bytes.resize(sz);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(sz));

    const auto located = fm::nvp::locate_targets(bytes, false);
    EXPECT_TRUE(located.valid);
    EXPECT_TRUE(located.init_d3d_rva != 0);
    EXPECT_TRUE(located.cfg_rva != 0);
    EXPECT_TRUE(located.gate.cmp_imm_rva != 0);
    EXPECT_TRUE(located.gate.setge_rva != 0);
    EXPECT_TRUE(located.cfg_layout.dynamic_decoded);
    EXPECT_TRUE(located.cfg_layout.sm_enable_off >= 0x20u && located.cfg_layout.sm_enable_off < 0x1000u);
    EXPECT_TRUE(located.cfg_layout.api_mask_off >= 0x20u && located.cfg_layout.api_mask_off < 0x1000u);
    EXPECT_TRUE(located.cfg_layout.allow_flag_off >= 0x40u && located.cfg_layout.allow_flag_off < 0x1000u);
    EXPECT_TRUE(located.cfg_layout.enabled_flag_off >= 0x80u && located.cfg_layout.enabled_flag_off < 0x4000u);
    if (located.cfg_rva == 0x7667D0u) {
        EXPECT_EQ(located.cfg_layout.init_done_off, 0x02u);
        EXPECT_EQ(located.cfg_layout.eval_done_off, 0x03u);
        EXPECT_EQ(located.cfg_layout.api_mask_off, 0x48u);
        EXPECT_EQ(located.cfg_layout.override_off, 0x4Cu);
        EXPECT_EQ(located.cfg_layout.vk_allow_off, 0x4Eu);
        EXPECT_EQ(located.cfg_layout.dx11_allow_off, 0x4Fu);
        EXPECT_EQ(located.cfg_layout.dx12_allow_off, 0x50u);
        EXPECT_EQ(located.cfg_layout.sm_enable_off, 0x6Cu);
        EXPECT_EQ(located.cfg_layout.etw_off, 0x7Au);
        EXPECT_EQ(located.cfg_layout.allow_flag_off, 0xE9u);
        EXPECT_EQ(located.cfg_layout.enabled_flag_off, 0x129Du);
    }

    const auto inv = fm::nvp::scan_fatbins(bytes);
    std::uint32_t total_rewritten = 0;
    std::uint32_t total_notes = 0;
    std::uint32_t total_fp8_skipped = 0;
    std::uint32_t total_sm120 = 0;
    for (const auto& item : inv) {
        total_rewritten += item.rewrite_preview.total_rewritten();
        total_notes += item.rewrite_preview.abi8_notes_patched;
        total_fp8_skipped += item.rewrite_preview.fp8_skipped;
        total_sm120 += item.rewrite_preview.sm120_untouched;
    }

    std::printf("[INFO] Live NvPresent64: %ls\n", newest_nvp.c_str());
    std::printf("[INFO]   NVP_Init_D3D=0x%X NVP_Init_Vulkan=0x%X cfg=0x%X gate_cmp=0x%X(imm=%u) setge=0x%X\n",
                located.init_d3d_rva, located.init_vulkan_rva, located.cfg_rva,
                located.gate.cmp_imm_rva, located.gate.original_imm, located.gate.setge_rva);
    std::printf("[INFO]   Fatbins=%zu nonFP8_rewritten=%u abi8_notes=%u fp8_skipped=%u sm120_untouched=%u\n",
                inv.size(), total_rewritten, total_notes, total_fp8_skipped, total_sm120);

    // On NVIDIA R580/R621 Smooth Motion drivers: exactly 20 non-FP8 modules + 17 FP8 modules = 37
    EXPECT_EQ(inv.size(), std::size_t{37});
    EXPECT_EQ(total_rewritten, 20u);
    EXPECT_EQ(total_fp8_skipped, 17u);
    EXPECT_EQ(total_sm120, 37u);
    if (total_notes > 0) {
        EXPECT_EQ(total_notes, 20u);
    }

    std::cout << "[PASS] test_live_driver_62147_readonly\n";
}

void test_nvp_cfg_decoder_variants() {
    // Verify synthetic legacy-style NvPresent64 PE64 layout where cfg offsets differ from 621.47
    // (e.g. sm_enable=+0x68, api_mask=+0x44, allow_flag=+0xE1, enabled_flag=+0x1285 via movzx)
    std::vector<std::byte> img(0x4000, std::byte{0});
    auto w16 = [&](std::size_t off, std::uint16_t v) { std::memcpy(img.data() + off, &v, 2); };
    auto w32 = [&](std::size_t off, std::uint32_t v) { std::memcpy(img.data() + off, &v, 4); };
    auto w64 = [&](std::size_t off, std::uint64_t v) { std::memcpy(img.data() + off, &v, 8); };

    w16(0x00, 0x5A4Du);
    w32(0x3C, 0x80u);
    w32(0x80, 0x00004550u);
    w16(0x84, 0x8664u);
    w16(0x86, 2u);    // 2 sections: .text, .data
    w16(0x94, 240u);
    w16(0x98, 0x020Bu);
    w32(0x98 + 56, 0x4000u);  // SizeOfImage
    w32(0x98 + 112, 0x2000u); // Export dir RVA (in .data for simplicity)
    w32(0x98 + 116, 0x100u);

    // Section 0: .text @ 0x1000..0x2000 (exec)
    const std::size_t sec_tbl = 0x80 + 24 + 240;
    std::memcpy(img.data() + sec_tbl, ".text\0\0\0", 8);
    w32(sec_tbl + 8, 0x1000u); w32(sec_tbl + 12, 0x1000u);
    w32(sec_tbl + 16, 0x1000u); w32(sec_tbl + 20, 0x1000u);
    w32(sec_tbl + 36, 0x60000020u);

    // Section 1: .data @ 0x2000..0x4000 (rw)
    std::memcpy(img.data() + sec_tbl + 40, ".data\0\0\0", 8);
    w32(sec_tbl + 48, 0x2000u); w32(sec_tbl + 52, 0x2000u);
    w32(sec_tbl + 56, 0x2000u); w32(sec_tbl + 60, 0x2000u);
    w32(sec_tbl + 76, 0xC0000040u);

    // Export directory @ 0x2000 with "NVP_Init_D3D" -> 0x1100
    w32(0x2000 + 20, 1u); w32(0x2000 + 24, 1u);
    w32(0x2000 + 28, 0x2040u); w32(0x2000 + 32, 0x2044u); w32(0x2000 + 36, 0x2048u);
    w32(0x2040, 0x1100u);
    w32(0x2044, 0x2050u);
    w16(0x2048, 0u);
    std::memcpy(img.data() + 0x2050, "NVP_Init_D3D\0", 13);

    // NVP_Init_D3D @ 0x1100: lea rcx, [rip+0xFF9 -> 0x2100]; call eval_cfg(0x1200); call is_en(0x1400); call dx11(0x1450); call dx12(0x1460)
    auto put = [&](std::size_t off, std::initializer_list<std::uint8_t> bytes) {
        std::size_t k = 0;
        for (auto b : bytes) img[off + k++] = std::byte{b};
    };
    put(0x1100, {0x48, 0x8D, 0x0D}); w32(0x1103, 0x2100u - 0x1107u);
    put(0x1107, {0xE8}); w32(0x1108, 0x1200u - 0x110Cu);
    put(0x110C, {0xE8}); w32(0x110D, 0x1400u - 0x1111u);
    put(0x1111, {0xE8}); w32(0x1112, 0x1450u - 0x1116u);
    put(0x1116, {0xE8}); w32(0x1117, 0x1460u - 0x111Bu);
    put(0x111B, {0xC3});

    // eval_cfg @ 0x1200 (after +32 bytes so prologue threshold passes)
    put(0x1200, {0x80, 0x79, 0x02, 0x00, 0x40, 0x38, 0x71, 0x03}); // initDone=2, evalDone=3
    put(0x1224, {0x39, 0x77, 0x68});                               // cmp [rdi+0x68], esi -> sm_enable=0x68
    put(0x1230, {0x85, 0x6F, 0x44});                               // test [rdi+0x44], ebp -> api_mask=0x44
    put(0x1238, {0x40, 0x38, 0x77, 0x4B});                         // cmp [rdi+0x4B], sil -> override=0x4B
    put(0x1240, {0x0F, 0xB6, 0x87}); w32(0x1243, 0xE1u);           // movzx eax, [rdi+0xE1] -> allow_flag=0xE1

    // is_en @ 0x1400 using `movzx eax, byte ptr [rcx+0x1285]; ret`
    put(0x1400, {0x0F, 0xB6, 0x81}); w32(0x1403, 0x1285u);
    put(0x1407, {0xC3});
    // dx11 @ 0x1450 -> [rcx+0x4E], dx12 @ 0x1460 -> [rcx+0x4F]
    put(0x1450, {0x0F, 0xB6, 0x41, 0x4E, 0xC3});
    put(0x1460, {0x0F, 0xB6, 0x41, 0x4F, 0xC3});

    // Gate @ 0x1500
    put(0x1500, {0x83, 0x79, 0x14, 0x03, 0x40, 0x0F, 0x9D, 0xC6, 0xC3});

    const auto loc = fm::nvp::locate_targets(img, true);
    EXPECT_TRUE(loc.valid);
    EXPECT_TRUE(loc.cfg_layout.dynamic_decoded);
    EXPECT_EQ(loc.cfg_rva, 0x2100u);
    EXPECT_EQ(loc.cfg_layout.sm_enable_off, 0x68u);
    EXPECT_EQ(loc.cfg_layout.api_mask_off, 0x44u);
    EXPECT_EQ(loc.cfg_layout.override_off, 0x4Bu);
    EXPECT_EQ(loc.cfg_layout.allow_flag_off, 0xE1u);
    EXPECT_EQ(loc.cfg_layout.vk_allow_off, 0x4Du);
    EXPECT_EQ(loc.cfg_layout.dx11_allow_off, 0x4Eu);
    EXPECT_EQ(loc.cfg_layout.dx12_allow_off, 0x4Fu);
    EXPECT_EQ(loc.cfg_layout.enabled_flag_off, 0x1285u);
    std::cout << "[PASS] test_nvp_cfg_decoder_variants\n";
}

void test_vtable_slot_hook() {
    using DummyFn = int (*)(void*);
    auto orig_a = +[](void*) -> int { return 11; };
    auto orig_b = +[](void*) -> int { return 22; };
    auto detour = +[](void*) -> int { return 99; };
    auto third_party = +[](void*) -> int { return 77; };

    void* vtbl_a[16]{};
    void* vtbl_b[16]{};
    vtbl_a[8] = reinterpret_cast<void*>(orig_a);
    vtbl_b[8] = reinterpret_cast<void*>(orig_b);

    struct FakeCom { void** vtbl; };
    FakeCom obj_a{vtbl_a};
    FakeCom obj_b{vtbl_b};

    fm::vtable::SlotHook hook;
    EXPECT_TRUE(hook.install(vtbl_a, 8, reinterpret_cast<void*>(detour)));
    // Idempotent second install on same vtable
    EXPECT_TRUE(hook.install(vtbl_a, 8, reinterpret_cast<void*>(detour)));
    EXPECT_EQ(hook.count(), std::size_t{1});
    EXPECT_TRUE(hook.owns_vtable(vtbl_a));
    EXPECT_TRUE(!hook.owns_vtable(vtbl_b));
    EXPECT_EQ(vtbl_a[8], reinterpret_cast<void*>(detour));
    EXPECT_EQ(hook.original_for<DummyFn>(&obj_a)(&obj_a), 11);

    // Distinct second vtable tracked independently
    EXPECT_TRUE(hook.install(vtbl_b, 8, reinterpret_cast<void*>(detour)));
    EXPECT_EQ(hook.count(), std::size_t{2});
    EXPECT_EQ(hook.original_for<DummyFn>(&obj_b)(&obj_b), 22);
    EXPECT_EQ(hook.original_raw_for(vtbl_b), reinterpret_cast<void*>(orig_b));

    // Simulate a third-party overlay chaining on top of vtbl_b[8]; restore_all must NOT clobber it!
    vtbl_b[8] = reinterpret_cast<void*>(third_party);
    hook.restore_all();
    EXPECT_EQ(vtbl_a[8], reinterpret_cast<void*>(orig_a));
    EXPECT_EQ(vtbl_b[8], reinterpret_cast<void*>(third_party));
    EXPECT_EQ(hook.count(), std::size_t{0});
    std::cout << "[PASS] test_vtable_slot_hook\n";
}

} // namespace

int main() {
    test_config_parser();
    test_nvof_adaptive_policy();
    test_fatbin_abi_v7_and_v8();
    test_live_driver_62147_readonly();
    test_nvp_cfg_decoder_variants();
    test_vtable_slot_hook();

    if (g_failures > 0) {
        std::cerr << "[FAIL] Total assertion failures: " << g_failures << "\n";
        return 1;
    }
    std::cout << "[ALL TESTS PASSED]\n";
    return 0;
}
