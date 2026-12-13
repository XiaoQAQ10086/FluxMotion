#include "backends/driver_ai/vulkan_hooks.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>

#include "MinHook.h"
#include "common/jsonl_logger.hpp"
#include "core/telemetry_hud.hpp"

namespace fm::vulkan_hooks {
namespace {

using PfnVkVoid = void (*)();
using VkGetInstanceProcAddrFn = PfnVkVoid (WINAPI*)(void* instance, const char* pName);
using VkGetDeviceProcAddrFn   = PfnVkVoid (WINAPI*)(void* device, const char* pName);
using VkQueuePresentKhrFn     = std::int32_t (WINAPI*)(void* queue, const void* pPresentInfo);
using NvpInitVulkanFn         = bool (WINAPI*)(void** out_gipa, void** out_gdpa, void* next_gipa);

struct VkState {
    EnsureNvpForVulkanFn ensure_cb = nullptr;
    bool enable_present_timing = false;
    LARGE_INTEGER qpc_freq{};

    std::mutex mu;
    std::atomic_bool hooked{false};
    std::atomic_bool nvp_inited{false};
    std::atomic_bool active_logged{false};
    std::atomic_uint64_t present_count{0};

    VkGetInstanceProcAddrFn orig_nvogl_gipa = nullptr;
    VkGetDeviceProcAddrFn   orig_nvogl_gdpa = nullptr;
    VkGetInstanceProcAddrFn nvp_gipa        = nullptr;
    VkGetDeviceProcAddrFn   nvp_gdpa        = nullptr;
    std::atomic<VkQueuePresentKhrFn> orig_queue_present{nullptr};
};

VkState g_vk;

bool read_file_bytes(const std::wstring& path, std::string& out) {
    std::ifstream ifs(path.c_str(), std::ios::binary);
    if (!ifs) return false;
    ifs.seekg(0, std::ios::end);
    const std::streamoff sz = ifs.tellg();
    if (sz <= 0 || sz > 2 * 1024 * 1024) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<std::size_t>(sz));
    return static_cast<bool>(ifs.read(out.data(), sz));
}

bool extract_json_string_after(const std::string& json, std::size_t start_pos,
                               std::size_t end_pos, const char* key, std::string& out) {
    const std::string pat = std::string("\"") + key + "\"";
    const std::size_t k = json.find(pat, start_pos);
    if (k == std::string::npos || k >= end_pos) return false;
    const std::size_t colon = json.find(':', k + pat.size());
    if (colon == std::string::npos || colon >= end_pos) return false;
    const std::size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos || q1 >= end_pos) return false;
    const std::size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 >= end_pos) return false;
    out = json.substr(q1 + 1, q2 - q1 - 1);
    return !out.empty();
}

bool find_nv_present_layer_procs(HMODULE nvogl_mod, void** out_gipa, void** out_gdpa,
                                 std::string& out_gipa_name, std::string& out_gdpa_name) {
    *out_gipa = nullptr;
    *out_gdpa = nullptr;

    // 1. Check nv-vk64.json adjacent to nvoglv64.dll for VK_LAYER_NV_present's official function names
    wchar_t mod_path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nvogl_mod, mod_path, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring json_path(mod_path, len);
        const std::size_t slash = json_path.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            json_path.replace(slash + 1, std::wstring::npos, L"nv-vk64.json");
            std::string json;
            if (read_file_bytes(json_path, json)) {
                const std::size_t layer_pos = json.find("\"VK_LAYER_NV_present\"");
                if (layer_pos != std::string::npos) {
                    const std::size_t end_pos = json.find('}', json.find("\"functions\"", layer_pos) + 1);
                    if (end_pos != std::string::npos) {
                        std::string g_name, d_name;
                        if (extract_json_string_after(json, layer_pos, end_pos, "vkGetInstanceProcAddr", g_name) &&
                            extract_json_string_after(json, layer_pos, end_pos, "vkGetDeviceProcAddr", d_name)) {
                            void* pg = reinterpret_cast<void*>(GetProcAddress(nvogl_mod, g_name.c_str()));
                            void* pd = reinterpret_cast<void*>(GetProcAddress(nvogl_mod, d_name.c_str()));
                            if (pg && pd) {
                                *out_gipa = pg;
                                *out_gdpa = pd;
                                out_gipa_name = std::move(g_name);
                                out_gdpa_name = std::move(d_name);
                                return true;
                            }
                        }
                    }
                }
            }
        }
    }

    // 2. Direct fallback to standard NVIDIA presentation layer export names
    if (void* pg = reinterpret_cast<void*>(GetProcAddress(nvogl_mod, "vk_gr2608GetInstanceProcAddr"))) {
        if (void* pd = reinterpret_cast<void*>(GetProcAddress(nvogl_mod, "vk_gr2608GetDeviceProcAddr"))) {
            *out_gipa = pg;
            *out_gdpa = pd;
            out_gipa_name = "vk_gr2608GetInstanceProcAddr";
            out_gdpa_name = "vk_gr2608GetDeviceProcAddr";
            return true;
        }
    }

    // 3. PE export table scan for vk_gr*GetInstanceProcAddr / GetDeviceProcAddr if NVIDIA renames gr2608
    const auto* base = reinterpret_cast<const std::uint8_t*>(nvogl_mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& exp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (exp_dir.VirtualAddress == 0 || exp_dir.Size == 0) return false;
    const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + exp_dir.VirtualAddress);
    const auto* names = reinterpret_cast<const std::uint32_t*>(base + exp->AddressOfNames);
    std::string g_found, d_found;
    for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
        const char* sym = reinterpret_cast<const char*>(base + names[i]);
        if (!sym || std::strncmp(sym, "vk_gr", 5) != 0) continue;
        const std::size_t slen = std::strlen(sym);
        if (slen > 19 && std::strcmp(sym + slen - 19, "GetInstanceProcAddr") == 0) {
            g_found = sym;
        } else if (slen > 17 && std::strcmp(sym + slen - 17, "GetDeviceProcAddr") == 0) {
            d_found = sym;
        }
    }
    if (!g_found.empty() && !d_found.empty()) {
        void* pg = reinterpret_cast<void*>(GetProcAddress(nvogl_mod, g_found.c_str()));
        void* pd = reinterpret_cast<void*>(GetProcAddress(nvogl_mod, d_found.c_str()));
        if (pg && pd) {
            *out_gipa = pg;
            *out_gdpa = pd;
            out_gipa_name = std::move(g_found);
            out_gdpa_name = std::move(d_found);
            return true;
        }
    }
    return false;
}

bool ensure_nvp_vulkan() {
    if (g_vk.nvp_inited.load(std::memory_order_acquire)) return true;

    std::lock_guard<std::mutex> lk(g_vk.mu);
    if (g_vk.nvp_inited.load(std::memory_order_relaxed)) return true;
    if (!g_vk.ensure_cb || !g_vk.orig_nvogl_gipa) return false;

    HMODULE nvp_mod = nullptr;
    std::uint32_t init_vk_rva = 0;
    if (!g_vk.ensure_cb(&nvp_mod, &init_vk_rva) || !nvp_mod) return false;

    auto init_vk = reinterpret_cast<NvpInitVulkanFn>(GetProcAddress(nvp_mod, "NVP_Init_Vulkan"));
    if (!init_vk && init_vk_rva != 0) {
        init_vk = reinterpret_cast<NvpInitVulkanFn>(reinterpret_cast<std::uintptr_t>(nvp_mod) + init_vk_rva);
    }
    if (!init_vk) {
        FM_LOG_ERR("[Vulkan] NVP_Init_Vulkan missing from NvPresent64.dll.");
        return false;
    }

    void* og = nullptr;
    void* od = nullptr;
    const bool ok = init_vk(&og, &od, reinterpret_cast<void*>(g_vk.orig_nvogl_gipa));
    FM_LOG_INF("[Vulkan] NVP_Init_Vulkan(next=VK_LAYER_NV_present) -> ok=%d gipa=%p gdpa=%p",
               ok ? 1 : 0, og, od);
    if (!ok || !og || !od) return false;

    g_vk.nvp_gipa = reinterpret_cast<VkGetInstanceProcAddrFn>(og);
    g_vk.nvp_gdpa = reinterpret_cast<VkGetDeviceProcAddrFn>(od);
    g_vk.nvp_inited.store(true, std::memory_order_release);
    return true;
}

std::int32_t WINAPI hooked_vk_queue_present(void* queue, const void* present_info) {
    auto orig = g_vk.orig_queue_present.load(std::memory_order_acquire);
    if (!orig) return -3;

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const std::int32_t rc = orig(queue, present_info);
    QueryPerformanceCounter(&t1);

    if (rc >= 0 && g_vk.qpc_freq.QuadPart > 0) {
        g_vk.present_count.fetch_add(1, std::memory_order_relaxed);
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                          static_cast<double>(g_vk.qpc_freq.QuadPart);
        fm::telemetry::record_present_sample(ms, "Vulkan", nullptr);
    }
    return rc;
}

PfnVkVoid maybe_wrap_queue_present(const char* name, PfnVkVoid fn) {
    if (!fn || !name || std::strcmp(name, "vkQueuePresentKHR") != 0) return fn;

    if (!g_vk.active_logged.exchange(true)) {
        FM_LOG_INF("[Checklist 5/6] Vulkan vkQueuePresentKHR bridged via VK_LAYER_NV_present -> NvPresent64!");
        fm::telemetry::notify_api_activity("Vulkan", nullptr, true);
    }
    if (g_vk.enable_present_timing) {
        g_vk.orig_queue_present.store(reinterpret_cast<VkQueuePresentKhrFn>(fn), std::memory_order_release);
        return reinterpret_cast<PfnVkVoid>(&hooked_vk_queue_present);
    }
    return fn;
}

PfnVkVoid WINAPI hooked_nvogl_gipa(void* instance, const char* name) {
    ensure_nvp_vulkan();
    if (g_vk.nvp_inited.load(std::memory_order_acquire) && g_vk.nvp_gipa) {
        // nvp_gipa already delegates unknown/non-hooked functions through next_gipa (orig_nvogl_gipa)
        return maybe_wrap_queue_present(name, g_vk.nvp_gipa(instance, name));
    }
    return g_vk.orig_nvogl_gipa(instance, name);
}

PfnVkVoid WINAPI hooked_nvogl_gdpa(void* device, const char* name) {
    ensure_nvp_vulkan();
    if (g_vk.nvp_inited.load(std::memory_order_acquire) && g_vk.nvp_gdpa) {
        // CRITICAL: nvp_gdpa handles next_gdpa from vkCreateDevice's VkLayerDeviceCreateInfo chain.
        // Returning its result directly (including nullptr for unimplemented EXTs) prevents calling
        // an uninitialized orig_nvogl_gdpa dispatch table.
        return maybe_wrap_queue_present(name, g_vk.nvp_gdpa(device, name));
    }
    return g_vk.orig_nvogl_gdpa(device, name);
}

} // namespace

void initialize(EnsureNvpForVulkanFn ensure_cb, bool enable_present_timing) {
    g_vk.ensure_cb = ensure_cb;
    g_vk.enable_present_timing = enable_present_timing;
    QueryPerformanceFrequency(&g_vk.qpc_freq);

    if (HMODULE nvogl = GetModuleHandleW(L"nvoglv64.dll")) {
        on_module_loaded(nvogl);
    }
}

void on_module_loaded(HMODULE mod) {
    if (!mod || g_vk.hooked.load(std::memory_order_acquire)) return;

    HMODULE nvogl = GetModuleHandleW(L"nvoglv64.dll");
    if (!nvogl) return;

    std::lock_guard<std::mutex> lk(g_vk.mu);
    if (g_vk.hooked.load(std::memory_order_relaxed)) return;

    void* p_gipa = nullptr;
    void* p_gdpa = nullptr;
    std::string gipa_name, gdpa_name;
    if (!find_nv_present_layer_procs(nvogl, &p_gipa, &p_gdpa, gipa_name, gdpa_name)) {
        FM_LOG_ERR("[Vulkan] VK_LAYER_NV_present exports not found in nvoglv64.dll.");
        return;
    }

    if (MH_CreateHook(p_gipa, reinterpret_cast<void*>(&hooked_nvogl_gipa),
                      reinterpret_cast<void**>(&g_vk.orig_nvogl_gipa)) != MH_OK ||
        MH_EnableHook(p_gipa) != MH_OK) {
        FM_LOG_ERR("[Vulkan] Failed to hook nvoglv64!%s.", gipa_name.c_str());
        return;
    }
    if (MH_CreateHook(p_gdpa, reinterpret_cast<void*>(&hooked_nvogl_gdpa),
                      reinterpret_cast<void**>(&g_vk.orig_nvogl_gdpa)) != MH_OK ||
        MH_EnableHook(p_gdpa) != MH_OK) {
        MH_DisableHook(p_gipa);
        FM_LOG_ERR("[Vulkan] Failed to hook nvoglv64!%s.", gdpa_name.c_str());
        return;
    }

    g_vk.hooked.store(true, std::memory_order_release);
    FM_LOG_INF("[Vulkan] Hooked nvoglv64.dll VK_LAYER_NV_present (%s / %s) for native layer-chain SM!",
               gipa_name.c_str(), gdpa_name.c_str());
}

bool is_active() noexcept {
    return g_vk.nvp_inited.load(std::memory_order_acquire) &&
           g_vk.active_logged.load(std::memory_order_acquire);
}

void shutdown() {
    g_vk.nvp_inited.store(false, std::memory_order_release);
}

} // namespace fm::vulkan_hooks
