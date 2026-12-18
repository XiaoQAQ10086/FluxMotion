#include <windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

#include "backends/driver_ai/nvp_driver_ai.hpp"
#include "backends/nvof/nvof_backend.hpp"
#include "common/abi.hpp"
#include "common/config.hpp"
#include "common/jsonl_logger.hpp"
#include "core/gpu_probe.hpp"
#include "core/telemetry_hud.hpp"

namespace {

std::mutex g_init_mu;
std::atomic_bool g_initialized{false};
HANDLE g_process_mutex = nullptr;
fm::config::Config g_cfg;
fm::gpu::ProbeResult g_gpu;
std::uint32_t g_active_backend = 0; // 0=None, 1=DriverAI, 2=NVOF

std::filesystem::path get_exe_path() {
    std::wstring buf(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) return {};
    buf.resize(n);
    return std::filesystem::path(buf);
}

bool is_helper_process(const std::filesystem::path& exe_path) {
    std::wstring stem = exe_path.stem().wstring();
    for (auto& ch : stem) ch = static_cast<wchar_t>(towlower(ch));
    static constexpr const wchar_t* kExcluded[] = {
        L"unitycrashhandler64",
        L"unitycrashhandler32",
        L"crashreportclient",
        L"crashpad_handler",
        L"cefprocess",
        L"qtwebengineprocess",
        L"unrealcefsubprocess",
        L"eadesktop",
        L"epicwebhelper"
    };
    for (const wchar_t* ex : kExcluded) {
        if (stem == ex) return true;
    }
    return false;
}

std::filesystem::path find_ini_path(const std::filesystem::path& proxy_dir, const std::filesystem::path& exe_dir) {
    if (!proxy_dir.empty()) {
        const auto p1 = proxy_dir / L"fluxmotion.ini";
        if (std::filesystem::exists(p1)) return p1;
    }
    if (!exe_dir.empty()) {
        const auto p2 = exe_dir / L"fluxmotion.ini";
        if (std::filesystem::exists(p2)) return p2;
    }
    return {};
}

std::string read_text_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

} // namespace

extern "C" {

__declspec(dllexport) std::int32_t FM_CALL FluxMotion_Bootstrap(const fm::abi::BootstrapRequest* req) {
    if (!req || req->struct_size < sizeof(fm::abi::BootstrapRequest) ||
        req->abi_version != fm::abi::kAbiVersion) {
        return -1;
    }

    std::lock_guard<std::mutex> lk(g_init_mu);
    if (g_initialized.load()) return 0;

    // Ensure process-wide single activation across multiple proxy copies
    wchar_t mutex_name[96]{};
    swprintf_s(mutex_name, L"Local\\FluxMotion.Core.v1.%lu", GetCurrentProcessId());
    SetLastError(ERROR_SUCCESS);
    HANDLE mtx = CreateMutexW(nullptr, FALSE, mutex_name);
    if (!mtx) return -2;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mtx);
        return 0; // Another proxy already bootstrapped core
    }
    g_process_mutex = mtx;

    const auto exe_path = get_exe_path();
    if (is_helper_process(exe_path)) {
        // Skip crash handlers / web helper subprocesses so they never touch CUDA or overwrite game logs
        CloseHandle(g_process_mutex);
        g_process_mutex = nullptr;
        return 0;
    }
    const auto exe_dir = exe_path.parent_path();
    const std::filesystem::path proxy_dir = (req->proxy_dir && *req->proxy_dir) ? std::filesystem::path(req->proxy_dir) : exe_dir;
    const std::wstring proxy_name = (req->proxy_name && *req->proxy_name) ? std::wstring(req->proxy_name) : L"<unknown>";

    // Load config (proxy_dir first, fallback to exe_dir for plugins/ .asi setups)
    const auto ini_path = find_ini_path(proxy_dir, exe_dir);
    if (!ini_path.empty()) {
        g_cfg = fm::config::parse_ini_text(read_text_file(ini_path));
    } else {
        g_cfg = fm::config::Config{};
    }

    // Initialize per-EXE logger so launcher/helper processes never overwrite the real game log
    const auto base_dir = !ini_path.empty() ? ini_path.parent_path() : proxy_dir;
    std::filesystem::path log_dir(g_cfg.log_directory);
    if (log_dir.is_relative()) log_dir = base_dir / log_dir;
    std::wstring log_file = L"fluxmotion.log";
    if (!exe_path.stem().empty()) {
        log_file = L"fluxmotion_" + exe_path.stem().wstring() + L".log";
    }
    fm::log::Logger::instance().initialize(log_dir, g_cfg.log_level, log_file);

    FM_LOG_INF("==================================================================");
    FM_LOG_INF("FluxMotion v%s (Built %s %s) | PID=%lu", FLUXMOTION_VERSION, __DATE__, __TIME__, GetCurrentProcessId());
    FM_LOG_INF("[Checklist 1/6] Proxy='%ls' (dir=%ls)", proxy_name.c_str(), proxy_dir.c_str());
    FM_LOG_INF("                EXE=%ls", exe_path.c_str());
    // Optional developer/test overrides via environment variables
    char env_buf[64]{};
    if (GetEnvironmentVariableA("FLUXMOTION_BACKEND", env_buf, sizeof(env_buf)) > 0) {
        fm::config::detail::parse_backend_pref(env_buf, g_cfg.backend);
    }
    if (GetEnvironmentVariableA("FLUXMOTION_MODE", env_buf, sizeof(env_buf)) > 0) {
        fm::config::detail::parse_quality_mode(env_buf, g_cfg.quality_mode);
    }

    FM_LOG_INF("                Config=%ls", ini_path.empty() ? L"<defaults (fluxmotion.ini not found)>" : ini_path.c_str());
    FM_LOG_INF("                Settings: Enabled=%d Backend=%s Mode=%s TripleBuf=%d MaxLat=%d NVOF(%s/%s/%d%%) D3D11Bridge=%d Vulkan=%d HUD=%d(VK=0x%X) StatsSec=%d LogLevel=%d",
               g_cfg.enabled ? 1 : 0,
               fm::config::backend_pref_name(g_cfg.backend),
               fm::config::quality_mode_name(g_cfg.quality_mode),
               g_cfg.effective_triple_buffering() ? 1 : 0,
               g_cfg.effective_max_frame_latency(),
               fm::config::nvof_flow_res_name(g_cfg.nvof_flow_res),
               fm::config::nvof_flow_quality_name(g_cfg.nvof_flow_quality),
               g_cfg.nvof_gpu_budget_percent,
               g_cfg.d3d11_bridge_enabled ? 1 : 0,
               g_cfg.enable_vulkan ? 1 : 0,
               g_cfg.hud_enabled ? 1 : 0, g_cfg.hud_toggle_vk,
               g_cfg.periodic_stats_seconds, g_cfg.log_level);
    for (const auto& w : g_cfg.warnings) {
        FM_LOG_ERR("[Config Warning] %s", w.c_str());
    }

    if (!g_cfg.enabled) {
        FM_LOG_INF("[General] Enabled=0 -> FluxMotion disabled (clean passthrough).");
        g_initialized = true;
        return 0;
    }

    // Probe GPUs via CUDA Driver API
    g_gpu = fm::gpu::probe_gpus();
    if (!g_gpu.has_nvidia) {
        FM_LOG_ERR("[Checklist 2/6] No NVIDIA CUDA GPU detected. FluxMotion staying passive.");
        g_initialized = true;
        return 0;
    }
    FM_LOG_INF("[Checklist 2/6] CUDA Driver API=%d.%d | NVIDIA GPUs=%zu | Primary: %s (SM %d.%d, %d SMs, %llu MB VRAM)",
               g_gpu.cuda_driver_version / 1000, (g_gpu.cuda_driver_version % 1000) / 10,
               g_gpu.devices.size(), g_gpu.primary.name.c_str(),
               g_gpu.primary.sm_major, g_gpu.primary.sm_minor,
               g_gpu.primary.mp_count, static_cast<unsigned long long>(g_gpu.primary.vram_mb));
    for (std::size_t i = 0; i < g_gpu.devices.size(); ++i) {
        const auto& d = g_gpu.devices[i];
        FM_LOG_INF("                GPU[%zu]: %s | SM %d.%d | %d SMs | %llu MB",
                   i, d.name.c_str(), d.sm_major, d.sm_minor, d.mp_count, static_cast<unsigned long long>(d.vram_mb));
    }

    // Route selection
    bool use_driver_ai = false;
    bool use_nvof = false;
    if (g_cfg.backend == fm::config::BackendPreference::DriverAI) {
        use_driver_ai = true;
    } else if (g_cfg.backend == fm::config::BackendPreference::NVOF) {
        use_nvof = true;
    } else if (g_cfg.backend == fm::config::BackendPreference::Auto) {
        if (g_gpu.has_sm86 || g_gpu.has_native_sm) {
            use_driver_ai = true;
        } else if (g_gpu.has_sm75) {
            use_nvof = true;
            FM_LOG_INF("[Checklist 2/6] RTX 20 (Turing SM 7.5) detected -> auto-routing to NVOF+HLSL hardware optical flow backend!");
        }
    }

    if (use_driver_ai) {
        if (fm::driver_ai::initialize(g_cfg, g_gpu)) {
            g_active_backend = 1;
            fm::telemetry::start(g_cfg, "DriverAI");
        } else if (g_cfg.backend == fm::config::BackendPreference::Auto) {
            FM_LOG_INF("[Checklist 3/6] DriverAI activation failed on this driver/config; auto-falling back to NVOF+HLSL backend!");
            fm::driver_ai::shutdown();
            if (fm::nvof::initialize(g_cfg, g_gpu)) {
                g_active_backend = 2;
                fm::telemetry::start(g_cfg, "NVOF");
            }
        }
    } else if (use_nvof) {
        if (fm::nvof::initialize(g_cfg, g_gpu)) {
            g_active_backend = 2;
            fm::telemetry::start(g_cfg, "NVOF");
        }
    }

    g_initialized = true;
    return 0;
}

__declspec(dllexport) std::int32_t FM_CALL FluxMotion_GetStatus(fm::abi::RuntimeStatus* out_status) {
    if (!out_status || out_status->struct_size < sizeof(fm::abi::RuntimeStatus)) return -1;
    std::memset(out_status, 0, sizeof(fm::abi::RuntimeStatus));
    out_status->struct_size = sizeof(fm::abi::RuntimeStatus);
    out_status->abi_version = fm::abi::kAbiVersion;
    out_status->initialized = g_initialized.load() ? 1u : 0u;
    out_status->active_backend = g_active_backend;
    out_status->gpu_sm_major = static_cast<std::uint32_t>(g_gpu.primary.sm_major);
    out_status->gpu_sm_minor = static_cast<std::uint32_t>(g_gpu.primary.sm_minor);
    if (g_active_backend == 1) {
        fm::driver_ai::fill_status(*out_status);
    } else if (g_active_backend == 2) {
        fm::nvof::fill_status(*out_status);
    }
    return 0;
}

} // extern "C"

namespace {

std::atomic_bool g_summary_logged{false};

void log_exit_summary_once() {
    if (g_summary_logged.exchange(true)) return;
    if (g_active_backend == 0) return;
    if (!fm::telemetry::has_any_graphics_activity()) {
        FM_LOG_INF("[Hint] No D3D11/D3D12/Vulkan rendering detected before process exit.");
        FM_LOG_INF("[Hint] If this is a launcher stub (e.g. UE4/UE5 root EXE), move FluxMotion into the real game EXE folder (e.g. ...\\Binaries\\Win64\\).");
    } else {
        const auto st = fm::telemetry::latest_stats();
        if (st.total_frames > 0) {
            FM_LOG_INF("[Session Summary] TotalFrames=%llu LastGameFPS=%.1f Out~%.1f Avg=%.2fms P95=%.2fms 1%%Low=%.1f Present=%.3fms",
                       static_cast<unsigned long long>(st.total_frames),
                       st.game_fps, st.out_fps, st.avg_frame_ms, st.p95_frame_ms, st.low1_fps, st.avg_present_ms);
        }
    }
}

} // namespace

extern "C" {

__declspec(dllexport) void FM_CALL FluxMotion_Shutdown() {
    log_exit_summary_once();
    if (g_active_backend == 1) {
        fm::telemetry::stop();
        fm::driver_ai::shutdown();
    } else if (g_active_backend == 2) {
        fm::telemetry::stop();
        fm::nvof::shutdown();
    }
    fm::log::Logger::instance().shutdown();
    if (g_process_mutex) {
        CloseHandle(g_process_mutex);
        g_process_mutex = nullptr;
    }
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
    } else if (reason == DLL_PROCESS_DETACH) {
        // Safe lock-free/flush-only summary write on process exit (never WaitForSingleObject under loader lock)
        log_exit_summary_once();
        if (!reserved) {
            fm::telemetry::stop();
        }
        fm::log::Logger::instance().shutdown();
    }
    return TRUE;
}
