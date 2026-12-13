#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <iterator>

#include "common/abi.hpp"

#if defined(FM_PROXY_VERSION)
#include "proxy/generated/version.inc"
#elif defined(FM_PROXY_WINMM)
#include "proxy/generated/winmm.inc"
#elif defined(FM_PROXY_DBGHELP)
#include "proxy/generated/dbghelp.inc"
#elif defined(FM_PROXY_DINPUT8)
#include "proxy/generated/dinput8.inc"
#elif defined(FM_PROXY_DXGI)
#include "proxy/generated/dxgi.inc"
#endif

namespace {

HMODULE g_self_module = nullptr;
std::atomic<HMODULE> g_real_module{nullptr};
std::atomic<HMODULE> g_core_module{nullptr};
std::atomic_bool g_bootstrap_started{false};
std::atomic_bool g_bootstrap_done{false};
HANDLE g_bootstrap_event = nullptr;
thread_local bool t_in_proxy_bootstrap = false;

void get_module_dir(HMODULE mod, wchar_t* out, DWORD cap) {
    out[0] = L'\0';
    const DWORD n = GetModuleFileNameW(mod, out, cap);
    if (n == 0 || n >= cap) {
        out[0] = L'\0';
        return;
    }
    wchar_t* slash = std::wcsrchr(out, L'\\');
    if (slash) *slash = L'\0';
}

bool file_exists(const wchar_t* path) {
    const DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void build_path(wchar_t* dst, std::size_t cap, const wchar_t* dir, const wchar_t* rel) {
    dst[0] = L'\0';
    if (!dir || !*dir) return;
    wcscpy_s(dst, cap, dir);
    wcscat_s(dst, cap, L"\\");
    wcscat_s(dst, cap, rel);
}

void run_core_bootstrap_once() {
    if (g_bootstrap_started.exchange(true)) return;
    t_in_proxy_bootstrap = true;

    wchar_t proxy_dir[MAX_PATH * 2]{};
    wchar_t exe_dir[MAX_PATH * 2]{};
    get_module_dir(g_self_module, proxy_dir, static_cast<DWORD>(std::size(proxy_dir)));
    get_module_dir(nullptr, exe_dir, static_cast<DWORD>(std::size(exe_dir)));

    // Search order for fluxmotion\fluxmotion_core.dll:
    //   1. <proxy_dir>\fluxmotion\fluxmotion_core.dll (normal install)
    //   2. <exe_dir>\fluxmotion\fluxmotion_core.dll   (ASI in plugins\ subdirectory)
    wchar_t core_path[MAX_PATH * 2]{};
    build_path(core_path, std::size(core_path), proxy_dir, L"fluxmotion\\fluxmotion_core.dll");
    if (!file_exists(core_path)) {
        build_path(core_path, std::size(core_path), exe_dir, L"fluxmotion\\fluxmotion_core.dll");
    }

    if (file_exists(core_path)) {
        HMODULE core = LoadLibraryExW(core_path, nullptr,
                                      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (core) {
            g_core_module.store(core);
            const auto bootstrap = reinterpret_cast<fm::abi::BootstrapFn>(
                GetProcAddress(core, "FluxMotion_Bootstrap"));
            if (bootstrap) {
                fm::abi::BootstrapRequest req{};
                req.struct_size = sizeof(req);
                req.abi_version = fm::abi::kAbiVersion;
                req.proxy_dir = proxy_dir;
                req.proxy_name = FLUXMOTION_PROXY_NAME_W;
                bootstrap(&req);
            }
        }
    }

    t_in_proxy_bootstrap = false;
    g_bootstrap_done.store(true);
    if (g_bootstrap_event) {
        SetEvent(g_bootstrap_event);
    }
}

DWORD WINAPI bootstrap_worker_thread(LPVOID) {
    run_core_bootstrap_once();
    return 0;
}

#if !defined(FM_PROXY_ASI)

INIT_ONCE g_real_dll_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK load_real_system_dll_once(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t proxy_dir[MAX_PATH * 2]{};
    get_module_dir(g_self_module, proxy_dir, static_cast<DWORD>(std::size(proxy_dir)));

    // Support chaining <name>-original.dll if user placed another mod alongside
    wchar_t chained_path[MAX_PATH * 2]{};
    wchar_t chained_name[64]{};
    wcscpy_s(chained_name, FLUXMOTION_PROXY_NAME_W);
    wcscat_s(chained_name, L"-original.dll");
    build_path(chained_path, std::size(chained_path), proxy_dir, chained_name);

    HMODULE real_mod = nullptr;
    if (file_exists(chained_path)) {
        real_mod = LoadLibraryExW(chained_path, nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!real_mod) {
        // CRITICAL: Must pass FULL System32 path (e.g. C:\Windows\System32\version.dll).
        // Passing a bare filename like "version.dll" causes Windows to match our OWN already-loaded
        // proxy module by basename, creating an infinite self-jump loop!
        wchar_t sys_dir[MAX_PATH]{};
        const UINT n = GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
        if (n > 0 && n < std::size(sys_dir)) {
            wchar_t sys_path[MAX_PATH * 2]{};
            wcscpy_s(sys_path, sys_dir);
            wcscat_s(sys_path, L"\\");
            wcscat_s(sys_path, FLUXMOTION_PROXY_NAME_W);
            wcscat_s(sys_path, L".dll");
            real_mod = LoadLibraryExW(sys_path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
    }
    if (real_mod == g_self_module) {
        real_mod = nullptr;
    }
    g_real_module.store(real_mod);
    return TRUE;
}

#endif // !FM_PROXY_ASI

} // namespace

#if !defined(FM_PROXY_ASI)

extern "C" {

void* g_fm_orig_funcs[kProxyExportCount] = {};

void* fm_proxy_resolve_slot(std::size_t slot) {
    // CRITICAL: NEVER invoke or wait on FluxMotion_Bootstrap() here!
    // During FluxMotion_Bootstrap(), Windows/DXGI/NVIDIA drivers themselves call exports
    // of version.dll / winmm.dll / dxgi.dll / dbghelp.dll on the SAME thread or under
    // the OS Loader Lock. Keeping slot resolution 100% pure System32 forwarding eliminates
    // all re-entrancy and loader-lock deadlocks.
    InitOnceExecuteOnce(&g_real_dll_once, load_real_system_dll_once, nullptr, nullptr);

#if defined(FM_PROXY_DXGI)
    // Only for dxgi.dll proxy: if called from game thread (not recursively from our own bootstrap)
    // and bootstrap is still initializing on the worker thread, wait briefly so NVP_Init_D3D
    // finishes before the game creates its first DXGI SwapChain.
    if (!t_in_proxy_bootstrap && !g_bootstrap_done.load() && g_bootstrap_event) {
        WaitForSingleObject(g_bootstrap_event, 3000);
    }
#endif

    HMODULE real_mod = g_real_module.load();
    if (!real_mod || slot >= kProxyExportCount) return nullptr;

    void* fn = reinterpret_cast<void*>(GetProcAddress(real_mod, kProxyExportNames[slot]));
    if (fn) {
        InterlockedExchangePointer(&g_fm_orig_funcs[slot], fn);
    }
    return fn;
}

} // extern "C"

#else

extern "C" __declspec(dllexport) void WINAPI InitializeASI() {
    run_core_bootstrap_once();
}

#endif

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_module = hinst;
        DisableThreadLibraryCalls(hinst);
        g_bootstrap_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (HANDLE th = CreateThread(nullptr, 65536, bootstrap_worker_thread, nullptr, 0, nullptr)) {
            CloseHandle(th);
        }
    }
    return TRUE;
}
