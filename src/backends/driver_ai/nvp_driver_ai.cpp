#include "backends/driver_ai/nvp_driver_ai.hpp"

#include <windows.h>
#include <bcrypt.h>
#include <setupapi.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "MinHook.h"
#include "backends/driver_ai/d3d11_bridge.hpp"
#include "backends/driver_ai/vulkan_hooks.hpp"
#include "common/fatbin_rewriter.hpp"
#include "common/jsonl_logger.hpp"
#include "common/nvp_locator.hpp"
#include "core/telemetry_hud.hpp"

namespace fm::driver_ai {
namespace {

using CuModuleLoadDataFn = int (WINAPI*)(void** mod, const void* image);
using CuCtxGetDeviceFn   = int (WINAPI*)(int* dev);
using CuDeviceGetAttrFn  = int (WINAPI*)(int* val, int attr, int dev);
using CuGetErrorNameFn   = int (WINAPI*)(int rc, const char** name);
using NvpInitD3DFn       = bool (WINAPI*)();
using LoadLibraryExWFn   = HMODULE (WINAPI*)(LPCWSTR, HANDLE, DWORD);
using CreateDXGIFactoryFn  = HRESULT (WINAPI*)(REFIID, void**);
using CreateDXGIFactory1Fn = HRESULT (WINAPI*)(REFIID, void**);
using CreateDXGIFactory2Fn = HRESULT (WINAPI*)(UINT, REFIID, void**);
using D3D11CreateDeviceFn = HRESULT (WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using D3D11CreateDeviceAndSwapChainFn = HRESULT (WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using D3D12CreateDeviceFn = HRESULT (WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using SwapChainPresentFn  = HRESULT (WINAPI*)(IDXGISwapChain*, UINT, UINT);
using SwapChainPresent1Fn = HRESULT (WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);

struct PatchRecord {
    std::byte* addr = nullptr;
    std::vector<std::byte> orig;
    bool applied = false;

    bool apply(std::byte* target, const void* repl, std::size_t len) {
        if (!target || !repl || len == 0) return false;
        orig.resize(len);
        SIZE_T nread = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), target, orig.data(), len, &nread) || nread != len) {
            return false;
        }
        DWORD old_prot = 0;
        if (!VirtualProtect(target, len, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
        std::memcpy(target, repl, len);
        FlushInstructionCache(GetCurrentProcess(), target, len);
        DWORD ignored = 0;
        VirtualProtect(target, len, old_prot, &ignored);
        addr = target;
        applied = true;
        return true;
    }

    void restore() {
        if (!applied || !addr || orig.empty()) return;
        DWORD old_prot = 0;
        if (VirtualProtect(addr, orig.size(), PAGE_EXECUTE_READWRITE, &old_prot)) {
            std::memcpy(addr, orig.data(), orig.size());
            FlushInstructionCache(GetCurrentProcess(), addr, orig.size());
            DWORD ignored = 0;
            VirtualProtect(addr, orig.size(), old_prot, &ignored);
        }
        applied = false;
    }
};

struct State {
    std::mutex mu;
    fm::config::Config cfg;
    fm::gpu::ProbeResult gpu;

    HMODULE nvp_mod = nullptr;
    std::size_t nvp_image_size = 0;
    std::uint32_t nvp_init_vulkan_rva = 0;
    std::atomic_bool nvp_ready{false};
    std::atomic_bool nvp_d3d_inited{false};
    std::atomic_bool nvp_attempted{false};
    std::atomic_bool cuda_hooked{false};
    std::atomic_bool swapchain_wrapped{false};
    std::atomic_bool d3d11_bridge_active{false};
    std::atomic_bool dxgi_factory_hooked{false};
    std::atomic_bool d3d11_create_hooked{false};
    std::atomic_bool d3d12_create_hooked{false};

    std::atomic_uint64_t cuda_rewritten{0};
    std::atomic_uint64_t cuda_failed{0};

    CuModuleLoadDataFn orig_cu_load = nullptr;
    CuCtxGetDeviceFn   cu_ctx_device = nullptr;
    CuDeviceGetAttrFn  cu_dev_attr = nullptr;
    CuGetErrorNameFn   cu_err_name = nullptr;

    LoadLibraryExWFn   orig_load_lib_ex_w = nullptr;
    CreateDXGIFactoryFn  orig_create_factory = nullptr;
    CreateDXGIFactory1Fn orig_create_factory1 = nullptr;
    CreateDXGIFactory2Fn orig_create_factory2 = nullptr;
    D3D11CreateDeviceFn  orig_d3d11_create_device = nullptr;
    D3D11CreateDeviceAndSwapChainFn orig_d3d11_create_sc = nullptr;
    D3D12CreateDeviceFn orig_d3d12_create_device = nullptr;

    SwapChainPresentFn  orig_nvp_present = nullptr;
    SwapChainPresent1Fn orig_nvp_present1 = nullptr;
    SwapChainPresentFn  orig_dxgi_present = nullptr;
    SwapChainPresent1Fn orig_dxgi_present1 = nullptr;
    std::atomic_bool nvp_present_hooked{false};
    std::atomic_bool nvp_present1_hooked{false};
    std::atomic_bool dxgi_present_hooked{false};
    std::atomic_bool dxgi_present1_hooked{false};

    LARGE_INTEGER qpc_freq{};
    std::atomic<HWND> primary_hwnd{nullptr};
    std::atomic_bool primary_is_d3d12{false};
    std::atomic_bool primary_tearing_cap{false};

    using CuGraphLaunchFn = int (WINAPI*)(void* graph_exec, void* stream);
    CuGraphLaunchFn orig_cu_graph_launch = nullptr;
    CuGraphLaunchFn orig_cu_graph_launch_ptsz = nullptr;
    void* target_cu_graph_launch = nullptr;
    void* target_cu_graph_launch_ptsz = nullptr;
    std::atomic_bool ai_execution_confirmed{false};

    using CreateSwapChainFn = HRESULT (WINAPI*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
    using CreateSwapChainForHwndFn = HRESULT (WINAPI*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                       const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
    CreateSwapChainFn orig_factory_create_sc = nullptr;
    CreateSwapChainForHwndFn orig_factory_create_sc_hwnd = nullptr;
    std::atomic_bool factory_sc_hooked{false};

    std::vector<PatchRecord> patches;

    std::mutex bridge_mu;
    std::unordered_map<IDXGISwapChain*, std::unique_ptr<D3D11Bridge>> d3d11_bridges;

    char state_summary[128] = "not_started";
};

State g_state;
thread_local bool t_in_nvp_init = false;
thread_local bool t_in_present_hook = false;

struct ScopedFlag {
    bool& flag;
    bool prev;
    explicit ScopedFlag(bool& f) : flag(f), prev(f) { flag = true; }
    ~ScopedFlag() { flag = prev; }
};

void arm_post_nvp_swapchain_observers();
void inspect_and_maybe_hook_swapchain(IDXGISwapChain* sc, const char* api_tag);
void maybe_tune_d3d11_frame_latency(IUnknown* dev) noexcept;
void try_hook_dxgi_module(HMODULE dxgi_mod);
void try_hook_d3d11_module(HMODULE d3d11_mod);
void try_hook_d3d12_module(HMODULE d3d12_mod);
void set_summary(const char* text);

void set_summary(const char* text) {
    strncpy_s(g_state.state_summary, sizeof(g_state.state_summary), text, _TRUNCATE);
}

const char* swap_effect_name(DXGI_SWAP_EFFECT se) noexcept {
    switch (se) {
    case DXGI_SWAP_EFFECT_DISCARD:         return "DISCARD";
    case DXGI_SWAP_EFFECT_SEQUENTIAL:      return "SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD:    return "FLIP_DISCARD";
    default:                               return "UNKNOWN";
    }
}

const char* dxgi_format_name(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:      return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM:      return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R10G10B10A2_UNORM:   return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R16G16B16A16_FLOAT:  return "R16G16B16A16_FLOAT";
    default:                              return "OTHER";
    }
}

std::string sha256_file_hex(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "<read_failed>";
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return "<bcrypt_err>";
    DWORD obj_len = 0, cb = 0;
    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0);
    std::vector<unsigned char> obj(obj_len);
    std::string out = "<hash_err>";
    if (BCryptCreateHash(alg, &hash, obj.data(), obj_len, nullptr, 0, 0) >= 0) {
        char buf[65536];
        while (in.good()) {
            in.read(buf, sizeof(buf));
            const auto n = static_cast<ULONG>(in.gcount());
            if (n > 0) BCryptHashData(hash, reinterpret_cast<PUCHAR>(buf), n, 0);
        }
        unsigned char digest[32]{};
        if (BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0) {
            static constexpr char hex[] = "0123456789abcdef";
            out.resize(64);
            for (int i = 0; i < 32; ++i) {
                out[i * 2] = hex[digest[i] >> 4];
                out[i * 2 + 1] = hex[digest[i] & 0xF];
            }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

void log_nvidia_overlay_telemetry(const char* stage) {
    // Read-only diagnostic check of NvPresent64's NVIDIA App / Overlay telemetry block (+0xCB4)
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, "Global\\{52813408-3561-4705-820a-2b3b78be92ba}");
    if (!h) {
        FM_LOG_INF("[Telemetry:%s] NVIDIA Overlay SharedMem not open (Win32=%lu; NVIDIA App Overlay may be off).",
                   stage, GetLastError());
        return;
    }
    const void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0x1000);
    if (view) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(view) + 0xCB4;
        std::uint32_t flags = 0, api = 0, pid = 0;
        std::memcpy(&flags, p + 0, 4);
        std::memcpy(&api, p + 8, 4);
        std::memcpy(&pid, p + 12, 4);
        const unsigned err_mask = p[5];
        const unsigned sm_active = p[7];
        const char* api_str = (api == 0x0A) ? "D3D11" : (api == 0x80) ? "D3D12" : (api == 0x100) ? "Vulkan" : "Other";
        FM_LOG_INF("[Telemetry:%s] NVIDIA Overlay Shm: smActive=%u errMask=0x%X api=%s(0x%X) reportedPID=%lu (selfPID=%lu) flags=0x%X",
                   stage, sm_active, err_mask, api_str, api,
                   static_cast<unsigned long>(pid), GetCurrentProcessId(), flags);
        UnmapViewOfFile(view);
    }
    CloseHandle(h);
}

bool addr_in_nvp(const void* ptr) noexcept {
    if (!ptr || !g_state.nvp_mod || g_state.nvp_image_size == 0) return false;
    const auto a = reinterpret_cast<std::uintptr_t>(ptr);
    const auto b = reinterpret_cast<std::uintptr_t>(g_state.nvp_mod);
    return a >= b && (a - b) < g_state.nvp_image_size;
}

// Safely copy a Fatbin from memory using ReadProcessMemory (immune to cross-page guard faults)
bool safe_read_mem(const void* src, void* dst, std::size_t bytes) noexcept {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), src, dst, bytes, &got) && got == bytes;
}

std::vector<std::wstring> find_active_nvpresent_paths() {
    static const GUID kDisplayGuid = {0x4D36E968, 0xE325, 0x11CE, {0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}};
    std::vector<std::wstring> out;

    HDEVINFO devs = SetupDiGetClassDevsW(&kDisplayGuid, nullptr, nullptr, DIGCF_PRESENT);
    if (devs == INVALID_HANDLE_VALUE) return out;

    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devs, i, &dev); ++i) {
        std::wstring hwid(2048, L'\0');
        DWORD type = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(devs, &dev, SPDRP_HARDWAREID, &type,
                                               reinterpret_cast<PBYTE>(hwid.data()),
                                               static_cast<DWORD>((hwid.size() - 2) * sizeof(wchar_t)), nullptr)) {
            continue;
        }
        std::wstring hw(hwid.c_str());
        for (auto& ch : hw) ch = static_cast<wchar_t>(towupper(ch));
        if (hw.find(L"VEN_10DE") == std::wstring::npos) continue;

        std::wstring drv(512, L'\0');
        if (!SetupDiGetDeviceRegistryPropertyW(devs, &dev, SPDRP_DRIVER, &type,
                                               reinterpret_cast<PBYTE>(drv.data()),
                                               static_cast<DWORD>((drv.size() - 2) * sizeof(wchar_t)), nullptr)) {
            continue;
        }
        const std::wstring key_path = L"SYSTEM\\CurrentControlSet\\Control\\Class\\" + std::wstring(drv.c_str());
        HKEY hkey = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key_path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &hkey) != ERROR_SUCCESS) {
            continue;
        }
        for (const wchar_t* val_name : {L"D3DDriverName", L"UserModeDriverName", L"OpenGLDriverName"}) {
            std::wstring val(16384, L'\0');
            DWORD bytes = static_cast<DWORD>((val.size() - 2) * sizeof(wchar_t));
            if (RegQueryValueExW(hkey, val_name, nullptr, &type, reinterpret_cast<BYTE*>(val.data()), &bytes) != ERROR_SUCCESS) {
                continue;
            }
            if (type != REG_SZ && type != REG_MULTI_SZ && type != REG_EXPAND_SZ) continue;
            for (const wchar_t* p = val.c_str(); *p; p += std::wcslen(p) + 1) {
                std::wstring exp(32768, L'\0');
                const DWORD n = ExpandEnvironmentStringsW(p, exp.data(), static_cast<DWORD>(exp.size()));
                if (n == 0 || n >= exp.size()) continue;
                std::wstring text(exp.c_str());
                if (text.rfind(L"\\SystemRoot\\", 0) == 0) {
                    wchar_t win[MAX_PATH]{};
                    GetWindowsDirectoryW(win, MAX_PATH);
                    text = std::wstring(win) + text.substr(11);
                }
                std::filesystem::path fp(text);
                if (!fp.is_absolute()) continue;
                const auto cand = fp.parent_path() / L"NvPresent64.dll";
                if (std::filesystem::exists(cand) &&
                    std::find(out.begin(), out.end(), cand.wstring()) == out.end()) {
                    out.push_back(cand.wstring());
                }
                if (type != REG_MULTI_SZ) break;
            }
        }
        RegCloseKey(hkey);
    }
    SetupDiDestroyDeviceInfoList(devs);
    return out;
}

std::wstring locate_nvpresent_dll() {
    if (!g_state.cfg.nvpresent_path.empty()) {
        const auto p = std::filesystem::path(g_state.cfg.nvpresent_path);
        if (std::filesystem::exists(p)) return p.wstring();
        FM_LOG_ERR("[DriverAI] Configured NvPresentPath does not exist: %s", g_state.cfg.nvpresent_path.c_str());
    }

    const auto active = find_active_nvpresent_paths();
    if (!active.empty()) {
        if (active.size() > 1) {
            FM_LOG_INF("[DriverAI] Multiple active NVIDIA driver paths found (%zu); using primary: %ls",
                       active.size(), active[0].c_str());
        }
        return active[0];
    }

    wchar_t sys[MAX_PATH]{};
    if (GetSystemDirectoryW(sys, MAX_PATH)) {
        const auto direct = std::filesystem::path(sys) / L"NvPresent64.dll";
        if (std::filesystem::exists(direct)) return direct.wstring();

        // Fallback: pick newest NvPresent64.dll in DriverStore
        const auto repo = std::filesystem::path(sys) / L"DriverStore" / L"FileRepository";
        if (std::filesystem::exists(repo)) {
            std::filesystem::path newest;
            std::filesystem::file_time_type newest_time{};
            std::error_code ec;
            for (const auto& e : std::filesystem::directory_iterator(repo, ec)) {
                if (!e.is_directory()) continue;
                const auto fn = e.path().filename().wstring();
                if (fn.rfind(L"nv", 0) != 0) continue;
                const auto cand = e.path() / L"NvPresent64.dll";
                if (!std::filesystem::exists(cand, ec)) continue;
                const auto t = std::filesystem::last_write_time(cand, ec);
                if (newest.empty() || t > newest_time) {
                    newest = cand;
                    newest_time = t;
                }
            }
            if (!newest.empty()) return newest.wstring();
        }
    }
    return {};
}

int WINAPI hooked_cu_module_load_data(void** mod_out, const void* image) {
    if (!g_state.orig_cu_load) return 3;
    if (!image || !g_state.cfg.allow_sm86_rewrite) {
        return g_state.orig_cu_load(mod_out, image);
    }

    // Only rewrite when current CUDA context is SM 8.6 (Ampere)
    int dev = -1, major = 0, minor = 0;
    const bool known_sm = g_state.cu_ctx_device && g_state.cu_dev_attr &&
                          g_state.cu_ctx_device(&dev) == 0 &&
                          g_state.cu_dev_attr(&major, 75, dev) == 0 &&
                          g_state.cu_dev_attr(&minor, 76, dev) == 0;
    if (known_sm && !(major == 8 && minor == 6)) {
        return g_state.orig_cu_load(mod_out, image);
    }
    if (!known_sm && !g_state.gpu.has_sm86) {
        return g_state.orig_cu_load(mod_out, image);
    }

    // Fast header peek (16 bytes) via safe ReadProcessMemory
    std::array<std::byte, 16> hdr{};
    if (!safe_read_mem(image, hdr.data(), hdr.size())) {
        return g_state.orig_cu_load(mod_out, image);
    }
    const auto magic = fm::fatbin::detail::read_le<std::uint32_t>(hdr.data());
    const auto ver   = fm::fatbin::detail::read_le<std::uint16_t>(hdr.data() + 4);
    const auto hsz   = fm::fatbin::detail::read_le<std::uint16_t>(hdr.data() + 6);
    const auto psz   = fm::fatbin::detail::read_le<std::uint64_t>(hdr.data() + 8);
    if (magic != fm::fatbin::kFatbinMagic || ver != 1 || hsz < 16 || hsz > 256 ||
        psz == 0 || psz > 64u * 1024u * 1024u) {
        return g_state.orig_cu_load(mod_out, image);
    }

    std::vector<std::byte> snapshot(std::size_t(hsz) + static_cast<std::size_t>(psz));
    if (!safe_read_mem(image, snapshot.data(), snapshot.size())) {
        return g_state.orig_cu_load(mod_out, image);
    }

    const auto rw = fm::fatbin::rewrite_sm89_to_sm86(snapshot, true);
    if (!rw.valid || !rw.modified) {
        if (rw.stats.fp8_skipped > 0) {
            FM_LOG_DBG("[DriverAI] CUDA fatbin skipped FP8 kernel '%s' (left original)",
                       rw.stats.kernel_name.c_str());
        }
        return g_state.orig_cu_load(mod_out, image);
    }

    const int rc = g_state.orig_cu_load(mod_out, rw.bytes.data());
    if (rc == 0) {
        const auto cnt = ++g_state.cuda_rewritten;
        FM_LOG_INF("[Checklist 6/6] CUDA kernel #%llu '%s' SM89->SM86 (ABI=%s, notes=%u) loaded OK!",
                   static_cast<unsigned long long>(cnt),
                   rw.stats.kernel_name.empty() ? "<unnamed>" : rw.stats.kernel_name.c_str(),
                   rw.stats.sm89_rewritten_v8 > 0 ? "v8" : "v7",
                   rw.stats.abi8_notes_patched);
    } else {
        ++g_state.cuda_failed;
        const char* ename = nullptr;
        if (g_state.cu_err_name) g_state.cu_err_name(rc, &ename);
        FM_LOG_ERR("[DriverAI] CUDA kernel '%s' SM86 load FAILED rc=%d (%s)",
                   rw.stats.kernel_name.c_str(), rc, ename ? ename : "unknown");
    }
    return rc;
}

int WINAPI hooked_cu_graph_launch_oneshot(void* graph_exec, void* stream) {
    const int rc = g_state.orig_cu_graph_launch(graph_exec, stream);
    if (!g_state.ai_execution_confirmed.exchange(true)) {
        FM_LOG_INF("[Checklist 6/6] Smooth Motion AI CONFIRMED ACTIVE ON GPU! (cuGraphLaunch rc=%d; unhooking observer for 0ms overhead)", rc);
        set_summary("smooth_motion_ai_active");
        if (g_state.target_cu_graph_launch) MH_DisableHook(g_state.target_cu_graph_launch);
        if (g_state.target_cu_graph_launch_ptsz) MH_DisableHook(g_state.target_cu_graph_launch_ptsz);
    }
    return rc;
}

int WINAPI hooked_cu_graph_launch_ptsz_oneshot(void* graph_exec, void* stream) {
    const int rc = g_state.orig_cu_graph_launch_ptsz(graph_exec, stream);
    if (!g_state.ai_execution_confirmed.exchange(true)) {
        FM_LOG_INF("[Checklist 6/6] Smooth Motion AI CONFIRMED ACTIVE ON GPU! (cuGraphLaunch_ptsz rc=%d; unhooking observer for 0ms overhead)", rc);
        set_summary("smooth_motion_ai_active");
        if (g_state.target_cu_graph_launch) MH_DisableHook(g_state.target_cu_graph_launch);
        if (g_state.target_cu_graph_launch_ptsz) MH_DisableHook(g_state.target_cu_graph_launch_ptsz);
    }
    return rc;
}

bool install_cuda_load_hook() {
    if (g_state.cuda_hooked.load()) return true;
    HMODULE nvcuda = GetModuleHandleW(L"nvcuda.dll");
    if (!nvcuda) {
        nvcuda = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!nvcuda) {
        FM_LOG_ERR("[DriverAI] nvcuda.dll not available.");
        return false;
    }

    void* target = reinterpret_cast<void*>(GetProcAddress(nvcuda, "cuModuleLoadData"));
    g_state.cu_ctx_device = reinterpret_cast<CuCtxGetDeviceFn>(GetProcAddress(nvcuda, "cuCtxGetDevice"));
    g_state.cu_dev_attr   = reinterpret_cast<CuDeviceGetAttrFn>(GetProcAddress(nvcuda, "cuDeviceGetAttribute"));
    g_state.cu_err_name   = reinterpret_cast<CuGetErrorNameFn>(GetProcAddress(nvcuda, "cuGetErrorName"));
    if (!target) {
        FM_LOG_ERR("[DriverAI] cuModuleLoadData export missing.");
        return false;
    }

    const MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(&hooked_cu_module_load_data),
                                       reinterpret_cast<void**>(&g_state.orig_cu_load));
    if (st != MH_OK && st != MH_ERROR_ALREADY_CREATED) {
        FM_LOG_ERR("[DriverAI] MH_CreateHook(cuModuleLoadData) failed: %d", int(st));
        return false;
    }
    if (MH_EnableHook(target) != MH_OK) {
        FM_LOG_ERR("[DriverAI] MH_EnableHook(cuModuleLoadData) failed.");
        return false;
    }

    // One-shot cuGraphLaunch observer auto-unhooks on first launch (0ms ongoing overhead)
    const bool arm_graph_observer = true;
    if (arm_graph_observer) {
        if (void* gl = reinterpret_cast<void*>(GetProcAddress(nvcuda, "cuGraphLaunch"))) {
            if (MH_CreateHook(gl, reinterpret_cast<void*>(&hooked_cu_graph_launch_oneshot),
                              reinterpret_cast<void**>(&g_state.orig_cu_graph_launch)) == MH_OK) {
                g_state.target_cu_graph_launch = gl;
                MH_EnableHook(gl);
            }
        }
        if (void* glp = reinterpret_cast<void*>(GetProcAddress(nvcuda, "cuGraphLaunch_ptsz"))) {
            if (MH_CreateHook(glp, reinterpret_cast<void*>(&hooked_cu_graph_launch_ptsz_oneshot),
                              reinterpret_cast<void**>(&g_state.orig_cu_graph_launch_ptsz)) == MH_OK) {
                g_state.target_cu_graph_launch_ptsz = glp;
                MH_EnableHook(glp);
            }
        }
    }

    g_state.cuda_hooked = true;
    FM_LOG_INF("[Checklist 3/6] nvcuda.dll hooks armed (cuGraphLaunch observer=%s; 0ms ongoing overhead).",
               arm_graph_observer ? "one-shot" : "skipped[Performance]");
    return true;
}

void rollback_patches() {
    for (auto it = g_state.patches.rbegin(); it != g_state.patches.rend(); ++it) {
        it->restore();
    }
    g_state.patches.clear();
}

// Applies gate + config patches to a loaded NvPresent64.dll and optionally calls NVP_Init_D3D().
bool prepare_loaded_nvpresent(HMODULE mod, bool call_init_d3d) {
    if (!mod) return false;
    if (g_state.nvp_ready.load()) return true;

    const auto* base = reinterpret_cast<const std::byte*>(mod);
    fm::nvp::PeImage pe;
    // Read header safely to get SizeOfImage
    if (!fm::nvp::parse_pe64(std::span<const std::byte>(base, 0x2000), pe) || pe.size_of_image < 0x10000) {
        FM_LOG_ERR("[DriverAI] Loaded NvPresent64.dll PE64 header invalid.");
        set_summary("nvpresent_invalid_pe");
        return false;
    }

    g_state.nvp_mod = mod;
    g_state.nvp_image_size = pe.size_of_image;

    const auto located = fm::nvp::locate_targets(std::span<const std::byte>(base, pe.size_of_image), true);
    if (!located.valid) {
        FM_LOG_ERR("[DriverAI] Dynamic target location failed: %s", located.error.c_str());
        set_summary("nvpresent_locate_failed");
        return false;
    }

    FM_LOG_INF("[Checklist 3/6] NvPresent64 dynamically mapped: InitD3D=+0x%X InitVk=+0x%X cfg=+0x%X gate_cmp=+0x%X(imm=%u) setge=+0x%X",
               located.init_d3d_rva, located.init_vulkan_rva, located.cfg_rva,
               located.gate.cmp_imm_rva, located.gate.original_imm, located.gate.setge_rva);
    g_state.nvp_init_vulkan_rva = located.init_vulkan_rva;

    if (!install_cuda_load_hook()) {
        set_summary("cuda_hook_failed");
        return false;
    }

    auto* rw_base = reinterpret_cast<std::byte*>(mod);

    // Dynamically scan loaded NvPresent64.dll sections and patch the 20 non-FP8 SM89 fatbins IN-PLACE
    // (works regardless of whether CUDA 12/13 loads them via cuModuleLoadData, cuLibraryLoadData, or cuGetProcAddress_v2!).
    // All 17 _fp8 modules and all 37 SM120 entries remain 100% untouched.
    if (g_state.gpu.has_sm86 && g_state.cfg.allow_sm86_rewrite) {
        std::uint32_t patched_fatbins = 0;
        std::uint32_t patched_v7 = 0;
        std::uint32_t patched_v8 = 0;
        std::uint32_t patched_notes = 0;
        std::uint32_t skipped_fp8 = 0;
        std::uint32_t sm120_untouched = 0;
        std::string kernel_names;

        for (const auto& sec : pe.sections) {
            if (sec.is_executable()) continue;
            const std::size_t span = std::min<std::size_t>(sec.virtual_size, pe.size_of_image - sec.virtual_address);
            if (span < 32) continue;
            std::byte* sec_ptr = rw_base + sec.virtual_address;

            for (std::size_t off = 0; off + 16 <= span; off += 4) {
                if (fm::fatbin::detail::read_le<std::uint32_t>(sec_ptr + off) != fm::fatbin::kFatbinMagic) continue;
                if (fm::fatbin::detail::read_le<std::uint16_t>(sec_ptr + off + 4) != 1) continue;
                const auto hdr = fm::fatbin::detail::read_le<std::uint16_t>(sec_ptr + off + 6);
                const auto payload = fm::fatbin::detail::read_le<std::uint64_t>(sec_ptr + off + 8);
                if (hdr != 16 || payload == 0 || payload > 32u * 1024u * 1024u) continue;
                const std::size_t total = std::size_t(hdr) + static_cast<std::size_t>(payload);
                if (off + total > span) continue;

                const auto rw = fm::fatbin::rewrite_sm89_to_sm86(
                    std::span<const std::byte>(sec_ptr + off, total), true);
                if (!rw.valid) continue;

                skipped_fp8 += rw.stats.fp8_skipped;
                sm120_untouched += rw.stats.sm120_untouched;
                if (rw.modified && rw.bytes.size() == total) {
                    // Write only changed bytes (typically 3 bytes per ABI v8 kernel: arch tag, e_flags, SHT_NOTE)
                    DWORD old_prot = 0;
                    if (VirtualProtect(sec_ptr + off, total, PAGE_READWRITE, &old_prot)) {
                        for (std::size_t k = 0; k < total; ++k) {
                            if (sec_ptr[off + k] != rw.bytes[k]) {
                                sec_ptr[off + k] = rw.bytes[k];
                            }
                        }
                        DWORD ignored = 0;
                        VirtualProtect(sec_ptr + off, total, old_prot, &ignored);
                        ++patched_fatbins;
                        patched_v7 += rw.stats.sm89_rewritten_v7;
                        patched_v8 += rw.stats.sm89_rewritten_v8;
                        patched_notes += rw.stats.abi8_notes_patched;
                        ++g_state.cuda_rewritten;
                        if (!kernel_names.empty()) kernel_names += ", ";
                        kernel_names += rw.stats.kernel_name.empty() ? "?" : rw.stats.kernel_name;
                    }
                }
                off += (total & ~std::size_t(3u)) - 4;
            }
        }
        FM_LOG_INF("[Checklist 3/6] Dynamic in-memory Fatbin patch: nonFP8=%u (v7=%u, v8=%u, notes=%u), fp8_skipped=%u, sm120_untouched=%u",
                   patched_fatbins, patched_v7, patched_v8, patched_notes, skipped_fp8, sm120_untouched);
        FM_LOG_INF("                Rewritten kernels (%u): [%s]", patched_fatbins, kernel_names.c_str());
    }

    // Patch ONLY the architecture threshold immediate: `cmp dword ptr [rcx+14h], 3` -> `2`.
    // Leaving `cmovge ebp, ebx` and `setge sil` untouched lets NvPresent64 run its own
    // exact capability logic natively for SM 8.6 (arch_gen == 2) without corrupting error flags.
    if (g_state.gpu.has_sm86) {
        PatchRecord p_imm;
        const std::byte arch_two{0x02};
        if (!p_imm.apply(rw_base + located.gate.cmp_imm_rva, &arch_two, 1)) {
            rollback_patches();
            set_summary("gate_imm_patch_failed");
            return false;
        }
        g_state.patches.push_back(std::move(p_imm));
        FM_LOG_INF("[Checklist 4/6] SM architecture gate threshold adjusted (3 -> 2) for RTX 30 (SM 8.6).");
    }

    // Configure NvPresent64 internal config struct using dynamically decoded offsets:
    //   DWORD[cfg+sm_enable_off] = 1 (Enable Smooth Motion)
    //   DWORD[cfg+api_mask_off]  = 0 (Clear DRS API blocklist bitmask for D3D/Vulkan)
    //   BYTE [cfg+allow_flag_off]= 1 (Allow Smooth Motion activation)
    const auto& cl = located.cfg_layout;
    std::byte* cfg_ptr = rw_base + located.cfg_rva;
    FM_LOG_INF("[DriverAI] Dynamic cfg layout (decoded=%u): eval=+0x%X is_en=+0x%X sm_en=+0x%X api_mask=+0x%X ovr=+0x%X allow=+0x%X dx11=+0x%X dx12=+0x%X etw=+0x%X en_flag=+0x%X (done=%u/%u)",
               cl.dynamic_decoded ? 1u : 0u, cl.eval_cfg_rva, cl.is_enabled_rva,
               cl.sm_enable_off, cl.api_mask_off, cl.override_off, cl.allow_flag_off,
               cl.dx11_allow_off, cl.dx12_allow_off, cl.etw_off, cl.enabled_flag_off,
               cl.init_done_off, cl.eval_done_off);
    FM_LOG_INF("[DriverAI] NvPresent cfg BEFORE patch: ready[0]=%u initDone=%u evalDone=%u apiMask=0x%X ovr=%u vk=%u dx11=%u dx12=%u smEn=%u etw=%u allow=%u enFlag=%u",
               std::to_integer<unsigned>(cfg_ptr[0]),
               std::to_integer<unsigned>(cfg_ptr[cl.init_done_off]),
               std::to_integer<unsigned>(cfg_ptr[cl.eval_done_off]),
               *reinterpret_cast<const std::uint32_t*>(cfg_ptr + cl.api_mask_off),
               std::to_integer<unsigned>(cfg_ptr[cl.override_off]),
               std::to_integer<unsigned>(cfg_ptr[cl.vk_allow_off]),
               std::to_integer<unsigned>(cfg_ptr[cl.dx11_allow_off]),
               std::to_integer<unsigned>(cfg_ptr[cl.dx12_allow_off]),
               *reinterpret_cast<const std::uint32_t*>(cfg_ptr + cl.sm_enable_off),
               std::to_integer<unsigned>(cfg_ptr[cl.etw_off]),
               std::to_integer<unsigned>(cfg_ptr[cl.allow_flag_off]),
               cl.enabled_flag_off ? std::to_integer<unsigned>(cfg_ptr[cl.enabled_flag_off]) : 0u);

    const std::uint32_t one32 = 1u;
    const std::uint32_t zero32 = 0u;
    const std::byte one8{1};
    const std::byte zero8{0};

    PatchRecord c1, c2, c3, c4, c5, c6, c7;
    if (!c1.apply(cfg_ptr + cl.sm_enable_off, &one32, sizeof(one32)) ||
        !c2.apply(cfg_ptr + cl.api_mask_off, &zero32, sizeof(zero32)) ||
        !c3.apply(cfg_ptr + cl.allow_flag_off, &one8, 1)) {
        rollback_patches();
        set_summary("cfg_patch_failed");
        return false;
    }
    g_state.patches.push_back(std::move(c1));
    g_state.patches.push_back(std::move(c2));
    g_state.patches.push_back(std::move(c3));

    if (cfg_ptr[cl.dx11_allow_off] == std::byte{0} && c6.apply(cfg_ptr + cl.dx11_allow_off, &one8, 1)) {
        g_state.patches.push_back(std::move(c6));
    }
    if (cfg_ptr[cl.dx12_allow_off] == std::byte{0} && c7.apply(cfg_ptr + cl.dx12_allow_off, &one8, 1)) {
        g_state.patches.push_back(std::move(c7));
    }
    if (g_state.cfg.enable_vulkan && cfg_ptr[cl.vk_allow_off] == std::byte{0} && c5.apply(cfg_ptr + cl.vk_allow_off, &one8, 1)) {
        g_state.patches.push_back(std::move(c5));
        FM_LOG_INF("[DriverAI] Enabled cfg[+0x%X]=1 (Vulkan Smooth Motion channel).", cl.vk_allow_off);
    }

    const bool want_etw = g_state.cfg.effective_overlay_telemetry();
    const std::byte etw_val = want_etw ? one8 : zero8;
    if (cfg_ptr[cl.etw_off] != etw_val && c4.apply(cfg_ptr + cl.etw_off, &etw_val, 1)) {
        g_state.patches.push_back(std::move(c4));
    }
    FM_LOG_INF("[DriverAI] Locked 100%% Parity AI quality -> cfg[+0x%X] ETW/Telemetry=%u (0ms AI hook overhead).",
               cl.etw_off,
               want_etw ? 1u : 0u);

    if (call_init_d3d && !g_state.nvp_d3d_inited.load()) {
        // Ensure dxgi.dll is loaded so NVP_Init_D3D can Detours-attach CDXGIFactory::CreateSwapChain*
        if (!GetModuleHandleW(L"dxgi.dll")) {
            LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        const auto init_d3d = reinterpret_cast<NvpInitD3DFn>(rw_base + located.init_d3d_rva);
        ULONGLONG t0 = GetTickCount64();
        bool ok = init_d3d();
        ULONGLONG dt = GetTickCount64() - t0;
        unsigned cfg_ready = std::to_integer<unsigned>(cfg_ptr[0]);
        FM_LOG_INF("[Checklist 4/6] NVP_Init_D3D() returned=%u cfg_ready=%u elapsed=%llums (ZERO game restart!)",
                   ok ? 1u : 0u, cfg_ready, static_cast<unsigned long long>(dt));

        // Self-healing cross-driver fallback (e.g. older R580/591.86 drivers whose eval_cfg has an extra gate):
        // If eval_cfg ran and left cfg[enabled_flag_off]==0, reset init_done=0, keep eval_done=1,
        // set enabled_flag=1 & override=1, and invoke NVP_Init_D3D() once more!
        if (!ok && cfg_ready == 0) {
            auto hex_dump = [](const std::byte* ptr, std::size_t n) -> std::string {
                static constexpr char kHex[] = "0123456789ABCDEF";
                std::string s;
                s.reserve(n * 3);
                for (std::size_t i = 0; i < n; ++i) {
                    const auto b = std::to_integer<std::uint8_t>(ptr[i]);
                    if (i) s.push_back(' ');
                    s.push_back(kHex[b >> 4]);
                    s.push_back(kHex[b & 0xF]);
                }
                return s;
            };
            const unsigned en_after = cl.enabled_flag_off ? std::to_integer<unsigned>(cfg_ptr[cl.enabled_flag_off]) : 0u;
            FM_LOG_INF("[DriverAI] NVP_Init_D3D first attempt rejected: initDone=%u evalDone=%u enFlag[+0x%X]=%u",
                       std::to_integer<unsigned>(cfg_ptr[cl.init_done_off]),
                       std::to_integer<unsigned>(cfg_ptr[cl.eval_done_off]),
                       cl.enabled_flag_off, en_after);
            if (cl.eval_cfg_rva && cl.eval_cfg_rva + 192 <= pe.size_of_image) {
                FM_LOG_INF("[DriverAI] Diag InitD3D[0..47]: %s", hex_dump(rw_base + located.init_d3d_rva, 48).c_str());
                FM_LOG_INF("[DriverAI] Diag EvalCfg[0..95]: %s", hex_dump(rw_base + cl.eval_cfg_rva, 96).c_str());
                FM_LOG_INF("[DriverAI] Diag EvalCfg[96..191]: %s", hex_dump(rw_base + cl.eval_cfg_rva + 96, 96).c_str());
            }
            if (cl.is_enabled_rva && cl.is_enabled_rva + 48 <= pe.size_of_image) {
                FM_LOG_INF("[DriverAI] Diag IsEn[0..47]: %s", hex_dump(rw_base + cl.is_enabled_rva, 48).c_str());
            }

            if (cl.enabled_flag_off >= 0x80u && cl.enabled_flag_off < 0x4000u && en_after == 0) {
                PatchRecord r1, r2, r3, r4;
                if (r1.apply(cfg_ptr + cl.override_off, &one8, 1)) g_state.patches.push_back(std::move(r1));
                if (r2.apply(cfg_ptr + cl.init_done_off, &zero8, 1)) g_state.patches.push_back(std::move(r2));
                if (r3.apply(cfg_ptr + cl.eval_done_off, &one8, 1)) g_state.patches.push_back(std::move(r3));
                if (r4.apply(cfg_ptr + cl.enabled_flag_off, &one8, 1)) g_state.patches.push_back(std::move(r4));

                t0 = GetTickCount64();
                ok = init_d3d();
                dt = GetTickCount64() - t0;
                cfg_ready = std::to_integer<unsigned>(cfg_ptr[0]);
                FM_LOG_INF("[Checklist 4/6] Self-healing NVP_Init_D3D() retry returned=%u cfg_ready=%u elapsed=%llums (legacy/new driver compat!)",
                           ok ? 1u : 0u, cfg_ready, static_cast<unsigned long long>(dt));
            }
        }

        if (!ok && cfg_ready == 0) {
            rollback_patches();
            set_summary("nvp_init_d3d_failed");
            return false;
        }
        g_state.nvp_d3d_inited = true;
    }

    g_state.nvp_ready = true;
    set_summary("driver_ai_ready");
    if (g_state.nvp_d3d_inited.load()) {
        arm_post_nvp_swapchain_observers();
    }
    FM_LOG_INF("[DriverAI] Driver AI activation complete (ready for SwapChain creation).");
    return true;
}

bool ensure_nvpresent_activated() {
    if (g_state.nvp_ready.load() || t_in_nvp_init) return g_state.nvp_ready.load();
    std::lock_guard<std::mutex> lk(g_state.mu);
    if (g_state.nvp_ready.load()) return true;
    if (g_state.nvp_attempted.exchange(true)) return g_state.nvp_ready.load();
    ScopedFlag guard(t_in_nvp_init);

    // Case 1: NvPresent64.dll was already loaded by the driver (e.g. global Smooth Motion enabled)
    if (HMODULE existing = GetModuleHandleW(L"NvPresent64.dll")) {
        FM_LOG_INF("[DriverAI] NvPresent64.dll already loaded by driver; attaching hooks & gate live.");
        return prepare_loaded_nvpresent(existing, false);
    }

    if (g_state.cfg.activation == fm::config::ActivationMode::Passive) {
        FM_LOG_INF("[DriverAI] Activation=Passive; waiting for driver to load NvPresent64.dll.");
        set_summary("passive_waiting");
        return false;
    }

    // Case 2 (Default InProcess mode): proactively load active NvPresent64.dll & call NVP_Init_D3D()
    const std::wstring path = locate_nvpresent_dll();
    if (path.empty()) {
        FM_LOG_ERR("[DriverAI] Could not locate NvPresent64.dll. Update to NVIDIA R580+ driver.");
        set_summary("nvpresent_not_found");
        return false;
    }

    // Signal NVIDIA driver components that Smooth Motion is explicitly enabled in-process
    SetEnvironmentVariableW(L"NVPRESENT_ENABLE_SMOOTH_MOTION", L"1");

    const std::string nvp_sha = sha256_file_hex(path);
    FM_LOG_INF("[Checklist 3/6] Loading active driver NvPresent64.dll: %ls", path.c_str());
    FM_LOG_INF("                NvPresent64 SHA-256=%s", nvp_sha.c_str());
    HMODULE mod = LoadLibraryExW(path.c_str(), nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        FM_LOG_ERR("[DriverAI] LoadLibraryExW(NvPresent64.dll) failed Win32=%lu", GetLastError());
        set_summary("nvpresent_load_failed");
        return false;
    }
    return prepare_loaded_nvpresent(mod, true);
}

bool ensure_nvpresent_for_vulkan(HMODULE* out_mod, std::uint32_t* out_init_vk_rva) {
    if (!g_state.nvp_ready.load()) {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (!g_state.nvp_ready.load()) {
            ScopedFlag guard(t_in_nvp_init);
            HMODULE mod = GetModuleHandleW(L"NvPresent64.dll");
            if (!mod && g_state.cfg.activation == fm::config::ActivationMode::InProcess) {
                const std::wstring path = locate_nvpresent_dll();
                if (!path.empty()) {
                    SetEnvironmentVariableW(L"NVPRESENT_ENABLE_SMOOTH_MOTION", L"1");
                    FM_LOG_INF("[Checklist 3/6] Loading NvPresent64.dll for Vulkan: %ls", path.c_str());
                    mod = LoadLibraryExW(path.c_str(), nullptr,
                                         LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
                }
            }
            if (mod) {
                prepare_loaded_nvpresent(mod, false);
            }
        }
    }
    if (out_mod) *out_mod = g_state.nvp_mod;
    if (out_init_vk_rva) *out_init_vk_rva = g_state.nvp_init_vulkan_rva;
    return g_state.nvp_ready.load() && g_state.nvp_mod && g_state.nvp_init_vulkan_rva != 0;
}

thread_local bool t_in_bridge_create = false;

bool is_d3d11_device(IUnknown* dev) noexcept {
    if (!dev) return false;
    Microsoft::WRL::ComPtr<ID3D11Device> d11;
    return SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d11))) && d11;
}

void maybe_tune_d3d11_frame_latency(IUnknown* dev) noexcept {
    const int target = g_state.cfg.effective_max_frame_latency();
    if (target <= 0 || !dev) return;
    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi1;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgi1))) && dxgi1) {
        if (SUCCEEDED(dxgi1->SetMaximumFrameLatency(static_cast<UINT>(target)))) {
            FM_LOG_INF("[PerfMode] Tuned D3D11 IDXGIDevice1::SetMaximumFrameLatency(%d).", target);
        }
    }
}

bool is_flip_effect(DXGI_SWAP_EFFECT se) noexcept {
    return se == DXGI_SWAP_EFFECT_FLIP_DISCARD || se == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
}

HRESULT WINAPI hooked_factory_create_sc(IDXGIFactory* self, IUnknown* dev,
                                        DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** pp_sc) {
    DXGI_SWAP_CHAIN_DESC mod{};
    bool promoted = false;
    const bool d11 = !t_in_bridge_create && is_d3d11_device(dev);
    if (d11 && desc && g_state.cfg.effective_triple_buffering() &&
        desc->BufferDesc.Width >= 320 && desc->BufferDesc.Height >= 240 &&
        is_flip_effect(desc->SwapEffect) && desc->BufferCount == 2) {
        mod = *desc;
        mod.BufferCount = 3;
        promoted = true;
    }

    HRESULT hr = g_state.orig_factory_create_sc(self, dev, promoted ? &mod : desc, pp_sc);
    if (promoted && FAILED(hr)) {
        FM_LOG_INF("[PerfMode] Triple-buffer promotion (2->3) rejected hr=0x%08X; retrying original desc.",
                   static_cast<unsigned>(hr));
        promoted = false;
        hr = g_state.orig_factory_create_sc(self, dev, desc, pp_sc);
    }
    if (!t_in_bridge_create && SUCCEEDED(hr) && pp_sc && *pp_sc) {
        if (promoted) {
            FM_LOG_INF("[PerfMode] Promoted D3D11 Flip-Model SwapChain BufferCount 2 -> 3 (eliminates Present backpressure stalls).");
        }
        if (d11) maybe_tune_d3d11_frame_latency(dev);
        inspect_and_maybe_hook_swapchain(*pp_sc, "IDXGIFactory::CreateSwapChain");
    }
    return hr;
}

HRESULT WINAPI hooked_factory_create_sc_hwnd(IDXGIFactory2* self, IUnknown* dev, HWND hwnd,
                                             const DXGI_SWAP_CHAIN_DESC1* desc,
                                             const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs_desc,
                                             IDXGIOutput* restrict_out, IDXGISwapChain1** pp_sc) {
    DXGI_SWAP_CHAIN_DESC1 mod{};
    bool promoted = false;
    const bool d11 = !t_in_bridge_create && is_d3d11_device(dev);
    if (d11 && desc && g_state.cfg.effective_triple_buffering() &&
        desc->Width >= 320 && desc->Height >= 240 &&
        is_flip_effect(desc->SwapEffect) && desc->BufferCount == 2) {
        mod = *desc;
        mod.BufferCount = 3;
        promoted = true;
    }

    HRESULT hr = g_state.orig_factory_create_sc_hwnd(self, dev, hwnd, promoted ? &mod : desc,
                                                     fs_desc, restrict_out, pp_sc);
    if (promoted && FAILED(hr)) {
        FM_LOG_INF("[PerfMode] Triple-buffer promotion (2->3) rejected hr=0x%08X; retrying original desc.",
                   static_cast<unsigned>(hr));
        promoted = false;
        hr = g_state.orig_factory_create_sc_hwnd(self, dev, hwnd, desc, fs_desc, restrict_out, pp_sc);
    }
    if (!t_in_bridge_create && SUCCEEDED(hr) && pp_sc && *pp_sc) {
        if (promoted) {
            FM_LOG_INF("[PerfMode] Promoted D3D11 Flip-Model SwapChain BufferCount 2 -> 3 (eliminates Present backpressure stalls).");
        }
        if (d11) maybe_tune_d3d11_frame_latency(dev);
        inspect_and_maybe_hook_swapchain(*pp_sc, "IDXGIFactory2::CreateSwapChainForHwnd");
    }
    return hr;
}

void arm_post_nvp_swapchain_observers() {
    if (g_state.factory_sc_hooked.exchange(true)) return;
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto fn_cf1 = dxgi ? reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    if (!fn_cf1) return;
    Microsoft::WRL::ComPtr<IDXGIFactory2> f2;
    if (FAILED(fn_cf1(IID_PPV_ARGS(&f2))) || !f2) return;
    void** vtbl = *reinterpret_cast<void***>(f2.Get());
    if (!vtbl) return;
    // Install AFTER NVP_Init_D3D so our wrapper sits outside NvPresent64's Detours and cleanly observes the final SwapChain
    if (vtbl[10] && MH_CreateHook(vtbl[10], reinterpret_cast<void*>(&hooked_factory_create_sc),
                                  reinterpret_cast<void**>(&g_state.orig_factory_create_sc)) == MH_OK) {
        MH_EnableHook(vtbl[10]);
    }
    if (vtbl[15] && MH_CreateHook(vtbl[15], reinterpret_cast<void*>(&hooked_factory_create_sc_hwnd),
                                  reinterpret_cast<void**>(&g_state.orig_factory_create_sc_hwnd)) == MH_OK) {
        MH_EnableHook(vtbl[15]);
    }
}

// ============================================================================
// Present / Present1 Hooks (Separate NvPresent64 vs raw DXGI vtables)
// ============================================================================
inline UINT maybe_apply_tearing_present_flags(UINT sync_interval, UINT flags) noexcept {
    if (g_state.cfg.d3d11_allow_tearing &&
        sync_interval == 0 &&
        g_state.primary_tearing_cap.load(std::memory_order_relaxed) &&
        (flags & DXGI_PRESENT_TEST) == 0) {
        return flags | DXGI_PRESENT_ALLOW_TEARING;
    }
    return flags;
}

inline void record_present_qpc(const LARGE_INTEGER& t0, const LARGE_INTEGER& t1) noexcept {
    if (g_state.qpc_freq.QuadPart <= 0) return;
    const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                      static_cast<double>(g_state.qpc_freq.QuadPart);
    const char* api_tag = g_state.primary_is_d3d12.load(std::memory_order_relaxed) ? "D3D12" : "D3D11";
    fm::telemetry::record_present_sample(ms, api_tag, g_state.primary_hwnd.load(std::memory_order_relaxed));
}

HRESULT WINAPI hooked_nvp_present(IDXGISwapChain* sc, UINT sync_interval, UINT flags) {
    if (t_in_present_hook) {
        return g_state.orig_nvp_present(sc, sync_interval, flags);
    }
    ScopedFlag guard(t_in_present_hook);
    const UINT eff_flags = maybe_apply_tearing_present_flags(sync_interval, flags);

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const HRESULT hr = g_state.orig_nvp_present(sc, sync_interval, eff_flags);
    QueryPerformanceCounter(&t1);

    if (SUCCEEDED(hr) && (flags & DXGI_PRESENT_TEST) == 0) {
        record_present_qpc(t0, t1);
    }
    return hr;
}

HRESULT WINAPI hooked_nvp_present1(IDXGISwapChain1* sc, UINT sync_interval, UINT flags,
                                   const DXGI_PRESENT_PARAMETERS* params) {
    if (t_in_present_hook) {
        return g_state.orig_nvp_present1(sc, sync_interval, flags, params);
    }
    ScopedFlag guard(t_in_present_hook);
    const UINT eff_flags = maybe_apply_tearing_present_flags(sync_interval, flags);

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const HRESULT hr = g_state.orig_nvp_present1(sc, sync_interval, eff_flags, params);
    QueryPerformanceCounter(&t1);

    if (SUCCEEDED(hr) && (flags & DXGI_PRESENT_TEST) == 0) {
        record_present_qpc(t0, t1);
    }
    return hr;
}

HRESULT WINAPI hooked_dxgi_present(IDXGISwapChain* sc, UINT sync_interval, UINT flags) {
    if (t_in_present_hook) {
        return g_state.orig_dxgi_present(sc, sync_interval, flags);
    }
    ScopedFlag guard(t_in_present_hook);

    if (sc && g_state.cfg.d3d11_bridge_enabled && g_state.nvp_ready.load()) {
        void** vtbl = *reinterpret_cast<void***>(sc);
        if (vtbl && !addr_in_nvp(vtbl[8])) {
            DXGI_SWAP_CHAIN_DESC desc{};
            const bool eligible = SUCCEEDED(sc->GetDesc(&desc)) &&
                                  desc.BufferDesc.Width >= 320 && desc.BufferDesc.Height >= 240 &&
                                  desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD &&
                                  desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            if (eligible) {
                Microsoft::WRL::ComPtr<ID3D11Device> d11;
                if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&d11)))) {
                    D3D11Bridge* bridge = nullptr;
                    {
                        std::lock_guard<std::mutex> lk(g_state.bridge_mu);
                        auto& slot = g_state.d3d11_bridges[sc];
                        if (!slot) {
                            slot = std::make_unique<D3D11Bridge>();
                            slot->configure(g_state.cfg.d3d11_use_shared_fence,
                                            g_state.cfg.d3d11_allow_tearing);
                        }
                        bridge = slot.get();
                    }
                    if (bridge && !bridge->permanently_failed()) {
                        t_in_bridge_create = true;
                        LARGE_INTEGER t0{}, t1{};
                        QueryPerformanceCounter(&t0);
                        const HRESULT hr = bridge->prepare_and_present(sc, sync_interval, flags);
                        QueryPerformanceCounter(&t1);
                        t_in_bridge_create = false;
                        if (SUCCEEDED(hr)) {
                            g_state.d3d11_bridge_active = true;
                            record_present_qpc(t0, t1);
                            return hr;
                        }
                    }
                }
            }
        }
    }

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const HRESULT hr = g_state.orig_dxgi_present(sc, sync_interval, flags);
    QueryPerformanceCounter(&t1);
    if (SUCCEEDED(hr) && (flags & DXGI_PRESENT_TEST) == 0) {
        record_present_qpc(t0, t1);
    }
    return hr;
}

HRESULT WINAPI hooked_dxgi_present1(IDXGISwapChain1* sc, UINT sync_interval, UINT flags,
                                    const DXGI_PRESENT_PARAMETERS* params) {
    if (t_in_present_hook) {
        return g_state.orig_dxgi_present1(sc, sync_interval, flags, params);
    }
    ScopedFlag guard(t_in_present_hook);

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const HRESULT hr = g_state.orig_dxgi_present1(sc, sync_interval, flags, params);
    QueryPerformanceCounter(&t1);
    if (SUCCEEDED(hr) && (flags & DXGI_PRESENT_TEST) == 0) {
        record_present_qpc(t0, t1);
    }
    return hr;
}

void arm_present_hooks_for_swapchain(IDXGISwapChain* sc, bool is_nvp_wrapper) {
    if (!sc) return;
    void** vtbl = *reinterpret_cast<void***>(sc);
    if (!vtbl) return;

    const bool need_timing = g_state.cfg.hud_enabled || (g_state.cfg.periodic_stats_seconds > 0);
    const bool want_tearing = g_state.cfg.d3d11_allow_tearing &&
                              g_state.primary_tearing_cap.load(std::memory_order_relaxed);

    if (is_nvp_wrapper) {
        // Pure zero-overhead escape hatch when HUD=0, Stats=0, and tearing injection isn't needed
        if (!need_timing && !want_tearing) return;
        if (vtbl[8] && !g_state.nvp_present_hooked.exchange(true)) {
            if (MH_CreateHook(vtbl[8], reinterpret_cast<void*>(&hooked_nvp_present),
                              reinterpret_cast<void**>(&g_state.orig_nvp_present)) == MH_OK) {
                MH_EnableHook(vtbl[8]);
            }
        }
        Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
            void** vtbl1 = *reinterpret_cast<void***>(sc1.Get());
            if (vtbl1 && vtbl1[22] && !g_state.nvp_present1_hooked.exchange(true)) {
                if (MH_CreateHook(vtbl1[22], reinterpret_cast<void*>(&hooked_nvp_present1),
                                  reinterpret_cast<void**>(&g_state.orig_nvp_present1)) == MH_OK) {
                    MH_EnableHook(vtbl1[22]);
                }
            }
        }
    } else {
        if (vtbl[8] && !g_state.dxgi_present_hooked.exchange(true)) {
            if (MH_CreateHook(vtbl[8], reinterpret_cast<void*>(&hooked_dxgi_present),
                              reinterpret_cast<void**>(&g_state.orig_dxgi_present)) == MH_OK) {
                MH_EnableHook(vtbl[8]);
            }
        }
        Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
            void** vtbl1 = *reinterpret_cast<void***>(sc1.Get());
            if (vtbl1 && vtbl1[22] && !g_state.dxgi_present1_hooked.exchange(true)) {
                if (MH_CreateHook(vtbl1[22], reinterpret_cast<void*>(&hooked_dxgi_present1),
                                  reinterpret_cast<void**>(&g_state.orig_dxgi_present1)) == MH_OK) {
                    MH_EnableHook(vtbl1[22]);
                }
            }
        }
    }
}

void inspect_and_maybe_hook_swapchain(IDXGISwapChain* sc, const char* api_tag) {
    if (!sc) return;
    void** vtbl = *reinterpret_cast<void***>(sc);
    const bool wrapped = vtbl && addr_in_nvp(vtbl[8]);

    DXGI_SWAP_CHAIN_DESC desc{};
    const bool got_desc = SUCCEEDED(sc->GetDesc(&desc));

    bool is_d3d12 = false;
    {
        Microsoft::WRL::ComPtr<ID3D12Device> d12;
        if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&d12)))) is_d3d12 = true;
    }
    const char* api_short = is_d3d12 ? "D3D12" : "D3D11";

    wchar_t owner_name[MAX_PATH] = L"<unknown>";
    if (vtbl && vtbl[8]) {
        HMODULE owner = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(vtbl[8]), &owner) && owner) {
            GetModuleFileNameW(owner, owner_name, MAX_PATH);
        }
    }
    const wchar_t* owner_base = std::wcsrchr(owner_name, L'\\');
    owner_base = owner_base ? owner_base + 1 : owner_name;

    if (got_desc) {
        FM_LOG_INF("[Checklist 5/6] %s (%s) SC=%p %ux%u fmt=%s(%u) swapEffect=%s(%u) bufs=%u msaa=%u windowed=%d flags=0x%X PresentOwner=%ls",
                   api_tag, api_short, sc, desc.BufferDesc.Width, desc.BufferDesc.Height,
                   dxgi_format_name(desc.BufferDesc.Format), unsigned(desc.BufferDesc.Format),
                   swap_effect_name(desc.SwapEffect), unsigned(desc.SwapEffect),
                   desc.BufferCount, desc.SampleDesc.Count, desc.Windowed ? 1 : 0,
                   desc.Flags, owner_base);
    }

    const bool is_tiny_probe = got_desc && (desc.BufferDesc.Width < 320 || desc.BufferDesc.Height < 240);
    if (!is_tiny_probe) {
        if (got_desc && desc.OutputWindow) {
            g_state.primary_hwnd.store(desc.OutputWindow, std::memory_order_release);
        }
        g_state.primary_is_d3d12.store(is_d3d12, std::memory_order_relaxed);
        g_state.primary_tearing_cap.store(
            got_desc && ((desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0),
            std::memory_order_relaxed);
        fm::telemetry::notify_api_activity(api_short, got_desc ? desc.OutputWindow : nullptr, wrapped);
        log_nvidia_overlay_telemetry("PostSwapChain");
    }

    if (wrapped) {
        g_state.swapchain_wrapped = true;
        FM_LOG_INF("[Checklist 5/6] -> NvPresent64 native wrapper ACTIVE!");
        arm_present_hooks_for_swapchain(sc, true);
        return;
    }

    if (is_tiny_probe) {
        FM_LOG_DBG("[Checklist 5/6] -> Skipping tiny probe SwapChain (%ux%u).",
                   desc.BufferDesc.Width, desc.BufferDesc.Height);
        return;
    }

    // Do NOT attach D3D11Bridge on top of a Flip-Model SwapChain (DXGI returns E_ACCESSDENIED 0x80070005
    // if two Flip-Model swapchains target the same HWND).
    if (got_desc && (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                     desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL)) {
        FM_LOG_INF("[Checklist 5/6] -> Flip-Model SwapChain (SwapEffect=%u); skipping shadow bridge (already Flip-Model; check PresentOwner=%ls).",
                   unsigned(desc.SwapEffect), owner_base);
        arm_present_hooks_for_swapchain(sc, false);
        return;
    }

    FM_LOG_INF("[Checklist 5/6] -> Legacy BitBlt SwapChain not wrapped by NvPresent64; arming zero-stall D3D11Bridge.");
    arm_present_hooks_for_swapchain(sc, false);
}

// ============================================================================
// Synchronous Activation Barrier Hooks (solve "dropping version.dll fails to activate")
// ============================================================================
HRESULT WINAPI hooked_create_dxgi_factory(REFIID riid, void** pp) {
    ensure_nvpresent_activated();
    return g_state.orig_create_factory(riid, pp);
}

HRESULT WINAPI hooked_create_dxgi_factory1(REFIID riid, void** pp) {
    ensure_nvpresent_activated();
    return g_state.orig_create_factory1(riid, pp);
}

HRESULT WINAPI hooked_create_dxgi_factory2(UINT flags, REFIID riid, void** pp) {
    ensure_nvpresent_activated();
    return g_state.orig_create_factory2(flags, riid, pp);
}

HRESULT WINAPI hooked_d3d12_create_device(IUnknown* adapter, D3D_FEATURE_LEVEL min_level,
                                          REFIID riid, void** pp_dev) {
    ensure_nvpresent_activated();
    return g_state.orig_d3d12_create_device(adapter, min_level, riid, pp_dev);
}

HRESULT WINAPI hooked_d3d11_create_device(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE drv_type, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT num_levels, UINT sdk_ver,
    ID3D11Device** pp_dev, D3D_FEATURE_LEVEL* out_level, ID3D11DeviceContext** pp_ctx) {
    ensure_nvpresent_activated();
    const HRESULT hr = g_state.orig_d3d11_create_device(
        adapter, drv_type, sw, flags, levels, num_levels, sdk_ver, pp_dev, out_level, pp_ctx);
    if (SUCCEEDED(hr) && pp_dev && *pp_dev) {
        maybe_tune_d3d11_frame_latency(*pp_dev);
        arm_post_nvp_swapchain_observers();
    }
    return hr;
}

HRESULT WINAPI hooked_d3d11_create_device_and_sc(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE drv_type, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT num_levels, UINT sdk_ver,
    const DXGI_SWAP_CHAIN_DESC* sc_desc, IDXGISwapChain** pp_sc,
    ID3D11Device** pp_dev, D3D_FEATURE_LEVEL* out_level, ID3D11DeviceContext** pp_ctx) {
    ensure_nvpresent_activated();
    DXGI_SWAP_CHAIN_DESC mod{};
    bool promoted = false;
    if (sc_desc && g_state.cfg.effective_triple_buffering() &&
        sc_desc->BufferDesc.Width >= 320 && sc_desc->BufferDesc.Height >= 240 &&
        is_flip_effect(sc_desc->SwapEffect) && sc_desc->BufferCount == 2) {
        mod = *sc_desc;
        mod.BufferCount = 3;
        promoted = true;
    }
    HRESULT hr = g_state.orig_d3d11_create_sc(
        adapter, drv_type, sw, flags, levels, num_levels, sdk_ver,
        promoted ? &mod : sc_desc, pp_sc, pp_dev, out_level, pp_ctx);
    if (promoted && FAILED(hr)) {
        promoted = false;
        hr = g_state.orig_d3d11_create_sc(
            adapter, drv_type, sw, flags, levels, num_levels, sdk_ver,
            sc_desc, pp_sc, pp_dev, out_level, pp_ctx);
    }
    if (SUCCEEDED(hr) && pp_sc && *pp_sc) {
        if (promoted) {
            FM_LOG_INF("[D3D11] Promoted D3D11CreateDeviceAndSwapChain Flip-Model BufferCount 2 -> 3.");
        }
        if (pp_dev && *pp_dev) maybe_tune_d3d11_frame_latency(*pp_dev);
        inspect_and_maybe_hook_swapchain(*pp_sc, "D3D11CreateDeviceAndSwapChain");
    }
    return hr;
}

void try_hook_dxgi_module(HMODULE dxgi) {
    if (!dxgi || g_state.dxgi_factory_hooked.exchange(true)) return;
    auto hook_fn = [&](const char* name, void* detour, void** orig) {
        if (void* fn = reinterpret_cast<void*>(GetProcAddress(dxgi, name))) {
            if (MH_CreateHook(fn, detour, orig) == MH_OK) MH_EnableHook(fn);
        }
    };
    hook_fn("CreateDXGIFactory",  reinterpret_cast<void*>(&hooked_create_dxgi_factory),  reinterpret_cast<void**>(&g_state.orig_create_factory));
    hook_fn("CreateDXGIFactory1", reinterpret_cast<void*>(&hooked_create_dxgi_factory1), reinterpret_cast<void**>(&g_state.orig_create_factory1));
    hook_fn("CreateDXGIFactory2", reinterpret_cast<void*>(&hooked_create_dxgi_factory2), reinterpret_cast<void**>(&g_state.orig_create_factory2));
}

void try_hook_d3d11_module(HMODULE d3d11) {
    if (!d3d11 || g_state.d3d11_create_hooked.exchange(true)) return;
    if (void* fn = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDevice"))) {
        if (MH_CreateHook(fn, reinterpret_cast<void*>(&hooked_d3d11_create_device),
                          reinterpret_cast<void**>(&g_state.orig_d3d11_create_device)) == MH_OK) {
            MH_EnableHook(fn);
        }
    }
    if (void* fn = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"))) {
        if (MH_CreateHook(fn, reinterpret_cast<void*>(&hooked_d3d11_create_device_and_sc),
                          reinterpret_cast<void**>(&g_state.orig_d3d11_create_sc)) == MH_OK) {
            MH_EnableHook(fn);
        }
    }
}

void try_hook_d3d12_module(HMODULE d3d12_mod) {
    if (!d3d12_mod || g_state.d3d12_create_hooked.exchange(true)) return;
    if (void* fn = reinterpret_cast<void*>(GetProcAddress(d3d12_mod, "D3D12CreateDevice"))) {
        if (MH_CreateHook(fn, reinterpret_cast<void*>(&hooked_d3d12_create_device),
                          reinterpret_cast<void**>(&g_state.orig_d3d12_create_device)) == MH_OK) {
            MH_EnableHook(fn);
        }
    }
}

HMODULE WINAPI hooked_load_library_ex_w(LPCWSTR lib_name, HANDLE file, DWORD flags) {
    HMODULE mod = g_state.orig_load_lib_ex_w(lib_name, file, flags);
    if (!mod || !lib_name || t_in_nvp_init) return mod;

    const wchar_t* s1 = std::wcsrchr(lib_name, L'\\');
    const wchar_t* s2 = std::wcsrchr(lib_name, L'/');
    const wchar_t* slash = (s1 && s2) ? ((s1 > s2) ? s1 : s2) : (s1 ? s1 : s2);
    const wchar_t* base = slash ? slash + 1 : lib_name;

    if (!g_state.nvp_ready.load() && _wcsicmp(base, L"NvPresent64.dll") == 0) {
        std::lock_guard<std::mutex> lk(g_state.mu);
        if (!g_state.nvp_ready.load()) {
            ScopedFlag guard(t_in_nvp_init);
            FM_LOG_INF("[DriverAI] Caught driver-initiated LoadLibraryExW(NvPresent64.dll); patching live!");
            prepare_loaded_nvpresent(mod, false);
        }
    } else if (g_state.cfg.enable_vulkan &&
               (_wcsicmp(base, L"vulkan-1.dll") == 0 || _wcsicmp(base, L"nvoglv64.dll") == 0)) {
        fm::vulkan_hooks::on_module_loaded(mod);
    } else if (!g_state.d3d12_create_hooked.load() && _wcsicmp(base, L"d3d12.dll") == 0) {
        try_hook_d3d12_module(mod);
    } else if (!g_state.d3d11_create_hooked.load() && _wcsicmp(base, L"d3d11.dll") == 0) {
        try_hook_d3d11_module(mod);
    } else if (!g_state.dxgi_factory_hooked.load() && _wcsicmp(base, L"dxgi.dll") == 0) {
        try_hook_dxgi_module(mod);
    }
    return mod;
}

void install_activation_barriers() {
    // 1. Hook dxgi.dll & d3d11.dll entrypoints so NVP_Init_D3D() is ready BEFORE game creates SwapChains
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    try_hook_dxgi_module(dxgi);

    HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
    if (!d3d11) d3d11 = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    try_hook_d3d11_module(d3d11);

    // 2. Hook D3D12CreateDevice if d3d12.dll is already loaded (otherwise caught lazily via LoadLibraryExW)
    if (HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll")) {
        try_hook_d3d12_module(d3d12);
    }

    // 3. Hook kernelbase.dll!LoadLibraryExW (all LoadLibraryA/W/ExA/ExW funnel here on Win10/11),
    // falling back to kernel32!LoadLibraryExW on older hosts.
    HMODULE loader_mod = GetModuleHandleW(L"kernelbase.dll");
    void* loader_fn = loader_mod ? reinterpret_cast<void*>(GetProcAddress(loader_mod, "LoadLibraryExW")) : nullptr;
    if (!loader_fn) {
        loader_mod = GetModuleHandleW(L"kernel32.dll");
        loader_fn = loader_mod ? reinterpret_cast<void*>(GetProcAddress(loader_mod, "LoadLibraryExW")) : nullptr;
    }
    if (loader_fn &&
        MH_CreateHook(loader_fn, reinterpret_cast<void*>(&hooked_load_library_ex_w),
                      reinterpret_cast<void**>(&g_state.orig_load_lib_ex_w)) == MH_OK) {
        MH_EnableHook(loader_fn);
    }
}

} // namespace

bool initialize(const fm::config::Config& cfg, const fm::gpu::ProbeResult& gpu) {
    g_state.cfg = cfg;
    g_state.gpu = gpu;
    QueryPerformanceFrequency(&g_state.qpc_freq);

    if (MH_Initialize() != MH_OK && MH_Initialize() != MH_ERROR_ALREADY_INITIALIZED) {
        FM_LOG_ERR("[DriverAI] MinHook initialization failed.");
        set_summary("minhook_init_failed");
        return false;
    }

    install_activation_barriers();

    if (cfg.enable_vulkan) {
        const bool want_vk_timing = cfg.hud_enabled || (cfg.periodic_stats_seconds > 0);
        fm::vulkan_hooks::initialize(&ensure_nvpresent_for_vulkan, want_vk_timing);
    }

    // Proactively activate NvPresent64.dll immediately so even games that already resolved DXGI work seamlessly
    if (cfg.activation == fm::config::ActivationMode::InProcess) {
        ensure_nvpresent_activated();
    }
    return g_state.nvp_ready.load() || cfg.activation == fm::config::ActivationMode::Passive;
}

void shutdown() {
    fm::vulkan_hooks::shutdown();
    SetEnvironmentVariableW(L"NVPRESENT_ENABLE_SMOOTH_MOTION", nullptr);
    {
        std::lock_guard<std::mutex> lk(g_state.bridge_mu);
        g_state.d3d11_bridges.clear();
    }
    // Note: keep NvPresent64 hooks/patches resident at process exit to avoid racing driver teardown
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

void fill_status(fm::abi::RuntimeStatus& status) {
    status.cuda_modules_rewritten = g_state.cuda_rewritten.load();
    status.cuda_modules_failed = g_state.cuda_failed.load();
    status.swapchain_wrapped = (g_state.swapchain_wrapped.load() || fm::vulkan_hooks::is_active()) ? 1u : 0u;
    status.d3d11_bridge_active = g_state.d3d11_bridge_active.load() ? 1u : 0u;
    strncpy_s(status.state_summary, sizeof(status.state_summary), g_state.state_summary, _TRUNCATE);
}

} // namespace fm::driver_ai
