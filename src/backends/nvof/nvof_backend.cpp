#include "backends/nvof/nvof_backend.hpp"

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "MinHook.h"
#include "backends/nvof/nvof_synthesizer.hpp"
#include "backends/nvof/nvof_vulkan.hpp"
#include "common/jsonl_logger.hpp"
#include "common/vtable_hook.hpp"
#include "core/telemetry_hud.hpp"

namespace fm::nvof {
namespace {

using Microsoft::WRL::ComPtr;

using CreateDXGIFactory1Fn = HRESULT (WINAPI*)(REFIID, void**);
using D3D11CreateDeviceFn  = HRESULT (WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                               const D3D_FEATURE_LEVEL*, UINT, UINT,
                                               ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using D3D11CreateDeviceAndSwapChainFn = HRESULT (WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using CreateSwapChainFn = HRESULT (WINAPI*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwndFn = HRESULT (WINAPI*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PresentFn       = HRESULT (WINAPI*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn      = HRESULT (WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT (WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using LoadLibraryExWFn = HMODULE (WINAPI*)(LPCWSTR, HANDLE, DWORD);

DXGI_FORMAT non_srgb(DXGI_FORMAT f) noexcept {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return f;
    }
}

// ============================================================================
// Per-SwapChain Session (handles both D3D11 native & D3D12 zero-CPU-stall ring-buffered SharedFence interop)
// ============================================================================
struct D3D12Interop {
    static constexpr UINT kCmdSlots = 6; // 3 cmd lists/frame x 2 frames in flight -> 0 CPU wait in steady state

    ComPtr<ID3D12Device> dev12;
    ComPtr<ID3D12CommandQueue> queue12;
    ComPtr<ID3D12CommandAllocator> alloc12[kCmdSlots];
    ComPtr<ID3D12GraphicsCommandList> cmd12[kCmdSlots];
    std::uint64_t slot_fence[kCmdSlots]{};
    UINT next_slot = 0;

    ComPtr<ID3D12Fence> fence12;
    HANDLE fence_event = nullptr;
    std::uint64_t fence_val = 0;

    ComPtr<ID3D12Resource> shared_in12;
    ComPtr<ID3D12Resource> shared_out12;

    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D11DeviceContext4> ctx11_4;
    ComPtr<ID3D11Fence> fence11;
    ComPtr<ID3D11Texture2D> shared_in11;
    ComPtr<ID3D11Texture2D> shared_out11;
    ComPtr<ID3D11RenderTargetView> shared_out11_rtv;

    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    bool ready = false;

    ~D3D12Interop() { reset(); }

    bool wait_fence_value(std::uint64_t target) noexcept {
        if (target == 0 || !fence12 || !fence_event) return true;
        if (fence12->GetCompletedValue() >= target) return true;
        if (FAILED(fence12->SetEventOnCompletion(target, fence_event))) return false;
        return WaitForSingleObject(fence_event, 500) == WAIT_OBJECT_0;
    }

    void wait_idle() noexcept {
        if (queue12 && fence12 && fence_event) {
            const std::uint64_t target = ++fence_val;
            if (SUCCEEDED(queue12->Signal(fence12.Get(), target))) {
                (void)wait_fence_value(target);
            }
        }
    }

    bool acquire_cmd_slot(UINT& out_slot) noexcept {
        const UINT s = next_slot;
        next_slot = (next_slot + 1u) % kCmdSlots;
        if (!wait_fence_value(slot_fence[s])) return false;
        if (FAILED(alloc12[s]->Reset()) || FAILED(cmd12[s]->Reset(alloc12[s].Get(), nullptr))) {
            return false;
        }
        out_slot = s;
        return true;
    }

    void reset() noexcept {
        wait_idle();
        shared_out11_rtv.Reset();
        shared_out11.Reset();
        shared_in11.Reset();
        fence11.Reset();
        ctx11_4.Reset();
        ctx11.Reset();
        dev11.Reset();
        shared_out12.Reset();
        shared_in12.Reset();
        fence12.Reset();
        for (UINT i = 0; i < kCmdSlots; ++i) {
            cmd12[i].Reset();
            alloc12[i].Reset();
            slot_fence[i] = 0;
        }
        next_slot = 0;
        dev12.Reset();
        if (fence_event) {
            CloseHandle(fence_event);
            fence_event = nullptr;
        }
        ready = false;
    }

    bool init(ID3D12CommandQueue* q, UINT w, UINT h, DXGI_FORMAT fmt) noexcept {
        reset();
        if (!q || w < 320 || h < 240) return false;
        queue12 = q;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev12))) || !dev12) return false;

        for (UINT i = 0; i < kCmdSlots; ++i) {
            if (FAILED(dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc12[i])))) return false;
            if (FAILED(dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc12[i].Get(), nullptr, IID_PPV_ARGS(&cmd12[i])))) return false;
            cmd12[i]->Close();
            slot_fence[i] = 0;
        }
        next_slot = 0;

        if (FAILED(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12)))) return false;
        fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fence_event) return false;

        // Create private D3D11 device on the exact same DXGI adapter
        HMODULE d3d11_mod = GetModuleHandleW(L"d3d11.dll");
        if (!d3d11_mod) d3d11_mod = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto fn_d3d11 = d3d11_mod ? reinterpret_cast<D3D11CreateDeviceFn>(GetProcAddress(d3d11_mod, "D3D11CreateDevice")) : nullptr;
        if (!fn_d3d11) return false;

        ComPtr<IDXGIAdapter> adapter;
        HMODULE dxgi_mod = GetModuleHandleW(L"dxgi.dll");
        auto fn_cf1 = dxgi_mod ? reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgi_mod, "CreateDXGIFactory1")) : nullptr;
        if (fn_cf1) {
            ComPtr<IDXGIFactory4> f4;
            if (SUCCEEDED(fn_cf1(IID_PPV_ARGS(&f4))) && f4) {
                const LUID luid = dev12->GetAdapterLuid();
                f4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
            }
        }

        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        const D3D_DRIVER_TYPE drv = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
        if (FAILED(fn_d3d11(adapter.Get(), drv, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                            levels, 2, D3D11_SDK_VERSION, &dev11, nullptr, &ctx11))) {
            return false;
        }
        if (FAILED(ctx11.As(&ctx11_4))) return false;

        ComPtr<ID3D11Device5> dev11_5;
        if (FAILED(dev11.As(&dev11_5))) return false;

        // Share fence D3D12 -> D3D11
        HANDLE h_fence = nullptr;
        if (FAILED(dev12->CreateSharedHandle(fence12.Get(), nullptr, GENERIC_ALL, nullptr, &h_fence))) return false;
        const HRESULT hr_f = dev11_5->OpenSharedFence(h_fence, IID_PPV_ARGS(&fence11));
        CloseHandle(h_fence);
        if (FAILED(hr_f)) return false;

        const DXGI_FORMAT eff_fmt = non_srgb(fmt);
        auto make_shared_pair = [&](ComPtr<ID3D12Resource>& r12, ComPtr<ID3D11Texture2D>& r11) -> bool {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = w;
            rd.Height = h;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = eff_fmt;
            rd.SampleDesc.Count = 1;
            // D3D12 -> D3D11 OpenSharedResource1 requires both ALLOW_RENDER_TARGET and ALLOW_SIMULTANEOUS_ACCESS
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            if (FAILED(dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r12)))) {
                return false;
            }
            HANDLE h_res = nullptr;
            if (FAILED(dev12->CreateSharedHandle(r12.Get(), nullptr, GENERIC_ALL, nullptr, &h_res))) return false;
            const HRESULT hr = dev11_5->OpenSharedResource1(h_res, IID_PPV_ARGS(&r11));
            CloseHandle(h_res);
            return SUCCEEDED(hr);
        };

        if (!make_shared_pair(shared_in12, shared_in11) ||
            !make_shared_pair(shared_out12, shared_out11)) {
            return false;
        }
        // Create direct RTV on shared_out11 so SynthesizePS writes straight into D3D12's shared output (0 extra copy!)
        D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
        rtvd.Format = eff_fmt;
        rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(dev11->CreateRenderTargetView(shared_out11.Get(), &rtvd, &shared_out11_rtv))) {
            return false;
        }

        width = w;
        height = h;
        format = eff_fmt;
        ready = true;
        return true;
    }

    bool signal_d3d11_to_d3d12() noexcept {
        if (!ready) return false;
        const std::uint64_t sig = ++fence_val;
        if (FAILED(ctx11_4->Signal(fence11.Get(), sig))) return false;
        ctx11->Flush();
        return SUCCEEDED(queue12->Wait(fence12.Get(), sig));
    }

    bool copy_backbuf_to_in(ID3D12Resource* backbuf) noexcept {
        if (!ready || !backbuf) return false;
        UINT s = 0;
        if (!acquire_cmd_slot(s)) return false;
        ID3D12GraphicsCommandList* cl = cmd12[s].Get();

        D3D12_RESOURCE_BARRIER b_pre[2]{};
        b_pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_pre[0].Transition = { backbuf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE };
        b_pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_pre[1].Transition = { shared_in12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
        cl->ResourceBarrier(2, b_pre);

        // Single copy: D3D11 only reads shared_in11, so shared_in12 stays intact for real-frame restore!
        cl->CopyResource(shared_in12.Get(), backbuf);

        D3D12_RESOURCE_BARRIER b_post[2]{};
        b_post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_post[0].Transition = { backbuf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT };
        b_post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_post[1].Transition = { shared_in12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON };
        cl->ResourceBarrier(2, b_post);

        if (FAILED(cl->Close())) return false;
        ID3D12CommandList* lists[] = { cl };
        queue12->ExecuteCommandLists(1, lists);

        const std::uint64_t sig = ++fence_val;
        if (FAILED(queue12->Signal(fence12.Get(), sig))) return false;
        slot_fence[s] = sig;
        return SUCCEEDED(ctx11_4->Wait(fence11.Get(), sig));
    }

    bool copy_src12_to_backbuf(ID3D12Resource* src12, D3D12_RESOURCE_STATES src_rest_state,
                               ID3D12Resource* backbuf, bool wait_d3d11) noexcept {
        if (!ready || !src12 || !backbuf) return false;
        if (wait_d3d11 && !signal_d3d11_to_d3d12()) {
            return false;
        }
        UINT s = 0;
        if (!acquire_cmd_slot(s)) return false;
        ID3D12GraphicsCommandList* cl = cmd12[s].Get();

        D3D12_RESOURCE_BARRIER b_pre[2]{};
        b_pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_pre[0].Transition = { backbuf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST };
        b_pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_pre[1].Transition = { src12, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                src_rest_state, D3D12_RESOURCE_STATE_COPY_SOURCE };
        cl->ResourceBarrier(2, b_pre);

        cl->CopyResource(backbuf, src12);

        D3D12_RESOURCE_BARRIER b_post[2]{};
        b_post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_post[0].Transition = { backbuf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT };
        b_post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b_post[1].Transition = { src12, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE, src_rest_state };
        cl->ResourceBarrier(2, b_post);

        if (FAILED(cl->Close())) return false;
        ID3D12CommandList* lists[] = { cl };
        queue12->ExecuteCommandLists(1, lists);
        const std::uint64_t sig = ++fence_val;
        if (SUCCEEDED(queue12->Signal(fence12.Get(), sig))) {
            slot_fence[s] = sig;
        }
        return true;
    }
};

struct SwapChainSession {
    std::mutex mu;
    bool is_d3d12 = false;
    bool failed = false;
    bool announced = false;
    bool budget_ready = false;
    bool logged_gpu_timing = false;
    UINT last_w = 0;
    UINT last_h = 0;
    double last_present_sec = 0.0;
    NvofBudgetController budget;
    ComPtr<ID3D12CommandQueue> d3d12_queue;
    D3D12Interop d12;
    NvofSynthesizer synth;
    HWND hwnd = nullptr;

    void reset_resources() noexcept {
        synth.reset();
        d12.reset();
        budget_ready = false;
        logged_gpu_timing = false;
        last_w = last_h = 0;
    }
};

struct State {
    fm::config::Config cfg;
    fm::gpu::ProbeResult gpu;
    LARGE_INTEGER qpc_freq{};

    CreateSwapChainFn orig_create_sc = nullptr;
    CreateSwapChainForHwndFn orig_create_sc_hwnd = nullptr;
    D3D11CreateDeviceFn orig_d3d11_create_dev = nullptr;
    D3D11CreateDeviceAndSwapChainFn orig_d3d11_create_sc = nullptr;

    fm::vtable::SlotHook present_hook;
    fm::vtable::SlotHook present1_hook;
    fm::vtable::SlotHook resize_hook;
    LoadLibraryExWFn orig_load_lib_ex_w = nullptr;

    std::atomic_bool factory_hooked{false};
    std::atomic_bool active_confirmed{false};
    std::atomic_uint64_t generated_frames{0};

    std::mutex sessions_mu;
    std::unordered_map<IDXGISwapChain*, std::unique_ptr<SwapChainSession>> sessions;
    char summary[128] = "nvof_initializing";
};

State& nv_state() {
    // Intentionally immortal heap-allocated singleton so process termination (ExitProcess)
    // never invokes D3D11/D3D12 COM Release() or nvOFDestroy() under the OS Loader Lock.
    static State* s = new State();
    return *s;
}
#define g_nv (nv_state())
thread_local bool t_in_nvof_present = false;
thread_local bool t_in_nvof_internal = false;

struct ScopedFlag {
    bool& flag;
    bool prev;
    explicit ScopedFlag(bool& f) : flag(f), prev(f) { flag = true; }
    ~ScopedFlag() { flag = prev; }
};

void set_summary(const char* s) {
    strncpy_s(g_nv.summary, sizeof(g_nv.summary), s, _TRUNCATE);
}

double now_seconds() noexcept {
    if (g_nv.qpc_freq.QuadPart <= 0) return 0.0;
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / static_cast<double>(g_nv.qpc_freq.QuadPart);
}

void observe_gpu_budget(SwapChainSession* sess, double now_sec, double real_frame_ms) noexcept {
    GpuTimingSample sample{};
    if (!sess->synth.consume_gpu_timing(sample)) return;

    const NvofProfile before = sess->budget.current();
    const bool switched = sess->budget.observe(sample.total_ms, real_frame_ms, now_sec);
    if (!sess->logged_gpu_timing && sess->budget.current_ema_gpu_ms() > 0.0) {
        sess->logged_gpu_timing = true;
        FM_LOG_INF("[NVOF] Measured steady GPU cost (%s): Cap=%.2fms OF+Synth=%.2fms Total=%.2fms (EMA=%.2fms, frame=%.2fms)",
                   nvof_profile_name(before), sample.of_ms, sample.synth_ms, sample.total_ms,
                   sess->budget.current_ema_gpu_ms(), real_frame_ms);
    }
    if (switched) {
        const NvofProfile after = sess->budget.current();
        sess->logged_gpu_timing = false;
        FM_LOG_INF("[NVOF] Auto-adapted profile %s -> %s (GPU=%.2fms, frame=%.2fms, budget=%d%%)",
                   nvof_profile_name(before), nvof_profile_name(after),
                   sample.total_ms, real_frame_ms, g_nv.cfg.nvof_gpu_budget_percent);
    }
}

void maybe_boost_render_thread() noexcept {
}

SwapChainSession* get_or_create_session(IDXGISwapChain* sc, IUnknown* dev_or_queue) {
    std::lock_guard<std::mutex> lk(g_nv.sessions_mu);
    auto& slot = g_nv.sessions[sc];
    if (!slot) {
        slot = std::make_unique<SwapChainSession>();
    }
    if (dev_or_queue && !slot->d3d12_queue) {
        ComPtr<ID3D12CommandQueue> q;
        if (SUCCEEDED(dev_or_queue->QueryInterface(IID_PPV_ARGS(&q))) && q) {
            slot->is_d3d12 = true;
            slot->d3d12_queue = q;
        }
    }
    return slot.get();
}

// Execute NVOF 2x frame generation for one Present call (returns true if we handled both Presents)
bool run_nvof_present_pair(IDXGISwapChain* sc, UINT sync_interval, UINT flags,
                           const DXGI_PRESENT_PARAMETERS* params1, HRESULT& out_hr) {
    if (!sc || (flags & DXGI_PRESENT_TEST) != 0) return false;

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc)) || desc.BufferDesc.Width < 320 || desc.BufferDesc.Height < 240) {
        return false;
    }

    SwapChainSession* sess = get_or_create_session(sc, nullptr);
    std::lock_guard<std::mutex> lk(sess->mu);
    if (sess->failed) return false;

    sess->hwnd = desc.OutputWindow;
    const double now_sec = now_seconds();
    const double real_frame_ms = (sess->last_present_sec > 0.0 && now_sec > sess->last_present_sec)
                                     ? ((now_sec - sess->last_present_sec) * 1000.0)
                                     : 0.0;
    sess->last_present_sec = now_sec;

    if (!sess->budget_ready || sess->last_w != desc.BufferDesc.Width || sess->last_h != desc.BufferDesc.Height) {
        sess->budget.configure(g_nv.cfg, desc.BufferDesc.Width, desc.BufferDesc.Height, now_sec);
        sess->last_w = desc.BufferDesc.Width;
        sess->last_h = desc.BufferDesc.Height;
        sess->budget_ready = true;
        sess->logged_gpu_timing = false;
    }
    const NvofProfile desired_profile = sess->budget.current();

    const bool flip_model = (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD ||
                             desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
    const bool allow_tearing = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    UINT gen_flags = (sync_interval == 0 && allow_tearing && desc.Windowed)
                         ? DXGI_PRESENT_ALLOW_TEARING
                         : 0u;
    if (flip_model && sync_interval == 0) {
        // Avoid stalling the game thread if the DXGI flip queue is momentarily saturated
        gen_flags |= DXGI_PRESENT_DO_NOT_WAIT;
    }
    const UINT gen_sync = (sync_interval > 0) ? 1u : 0u;

    auto do_present = [&](UINT si, UINT fl) -> HRESULT {
        if (params1) {
            if (auto p1 = g_nv.present1_hook.original_for<Present1Fn>(sc)) {
                return p1(static_cast<IDXGISwapChain1*>(sc), si, fl, params1);
            }
        }
        if (auto p0 = g_nv.present_hook.original_for<PresentFn>(sc)) {
            return p0(sc, si, fl);
        }
        return E_UNEXPECTED;
    };

    if (!sess->is_d3d12) {
        // Check if this is actually a D3D11 SwapChain
        ComPtr<ID3D11Device> dev11;
        if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev11))) || !dev11) {
            return false;
        }
        ComPtr<ID3D11DeviceContext> ctx11;
        dev11->GetImmediateContext(&ctx11);
        if (!ctx11) return false;

        if (!sess->synth.ready() || sess->synth.width() != desc.BufferDesc.Width ||
            sess->synth.height() != desc.BufferDesc.Height ||
            sess->synth.profile() != desired_profile) {
            if (!sess->synth.initialize(dev11.Get(), ctx11.Get(),
                                        desc.BufferDesc.Width, desc.BufferDesc.Height,
                                        desc.BufferDesc.Format, desired_profile)) {
                sess->failed = true;
                FM_LOG_ERR("[NVOF] D3D11 synthesizer init failed for %ux%u.",
                           desc.BufferDesc.Width, desc.BufferDesc.Height);
                return false;
            }
            if (!sess->announced) {
                sess->announced = true;
                g_nv.active_confirmed = true;
                set_summary("nvof_d3d11_active");
                fm::telemetry::notify_api_activity("D3D11", desc.OutputWindow, true);
                FM_LOG_INF("[Checklist 5/6] NVOF D3D11 2x frame generation ACTIVE (%ux%u, profile=%s, adaptive=%d)!",
                           desc.BufferDesc.Width, desc.BufferDesc.Height,
                           nvof_profile_name(desired_profile),
                           sess->budget.adaptive() ? 1 : 0);
            }
        }

        ComPtr<ID3D11Texture2D> backbuf;
        if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&backbuf))) || !backbuf) return false;

        const bool generated = sess->synth.process_frame(backbuf.Get());
        observe_gpu_budget(sess, now_sec, real_frame_ms);
        if (!generated) {
            return false; // Frame #1 seeded history; let caller do normal single Present
        }

        // 1. Write midpoint frame (t=0.5) & Present (skip gracefully if flip queue busy)
        if (!sess->synth.blit_to_texture(sess->synth.generated_texture(), backbuf.Get())) {
            return false;
        }
        HRESULT hr_gen = do_present(gen_sync, gen_flags);
        if (hr_gen == DXGI_ERROR_WAS_STILL_DRAWING) {
            // Queue momentarily full; restore real frame into same backbuffer and present normally
            sess->synth.blit_to_texture(sess->synth.current_original_texture(), backbuf.Get());
            out_hr = do_present(sync_interval, flags);
            return true;
        }
        if (FAILED(hr_gen)) {
            out_hr = hr_gen;
            return true;
        }

        // 2. Re-fetch backbuffer (rotates on Flip-Model), restore original real frame (t=1.0) & Present
        backbuf.Reset();
        if (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&backbuf))) && backbuf) {
            sess->synth.blit_to_texture(sess->synth.current_original_texture(), backbuf.Get());
        }
        out_hr = do_present(sync_interval, flags);
        ++g_nv.generated_frames;
        return true;
    }

    // D3D12 Path: Zero-CPU-stall SharedFence interop (zero backup12 + direct shared_out11 RTV synthesis!)
    if (!sess->d3d12_queue) return false;

    const bool need_d12_init = !sess->d12.ready ||
                               sess->d12.width != desc.BufferDesc.Width ||
                               sess->d12.height != desc.BufferDesc.Height;
    if (need_d12_init) {
        sess->synth.reset();
        sess->d12.reset();
        if (!sess->d12.init(sess->d3d12_queue.Get(), desc.BufferDesc.Width, desc.BufferDesc.Height,
                            desc.BufferDesc.Format)) {
            sess->failed = true;
            FM_LOG_ERR("[NVOF] D3D12 cross-API interop init failed for %ux%u.",
                       desc.BufferDesc.Width, desc.BufferDesc.Height);
            return false;
        }
    }

    if (!sess->synth.ready() || sess->synth.width() != desc.BufferDesc.Width ||
        sess->synth.height() != desc.BufferDesc.Height ||
        sess->synth.profile() != desired_profile) {
        if (!need_d12_init) {
            // Drain GPU before swapping NVOF profile on existing D3D12 interop device
            sess->d12.wait_idle();
        }
        if (!sess->synth.initialize(sess->d12.dev11.Get(), sess->d12.ctx11.Get(),
                                    desc.BufferDesc.Width, desc.BufferDesc.Height,
                                    desc.BufferDesc.Format, desired_profile)) {
            sess->failed = true;
            FM_LOG_ERR("[NVOF] D3D12 synthesizer init failed for %ux%u.",
                       desc.BufferDesc.Width, desc.BufferDesc.Height);
            return false;
        }
        if (!sess->announced) {
            sess->announced = true;
            g_nv.active_confirmed = true;
            set_summary("nvof_d3d12_active");
            fm::telemetry::notify_api_activity("D3D12", desc.OutputWindow, true);
            FM_LOG_INF("[Checklist 5/6] NVOF D3D12 2x frame generation ACTIVE (%ux%u, SharedFence, profile=%s, adaptive=%d)!",
                       desc.BufferDesc.Width, desc.BufferDesc.Height,
                       nvof_profile_name(desired_profile),
                       sess->budget.adaptive() ? 1 : 0);
        }
    }

    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return false;

    const UINT idx0 = sc3->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> bb0;
    if (FAILED(sc->GetBuffer(idx0, IID_PPV_ARGS(&bb0))) || !bb0) return false;

    // 1. D3D12 copies backbuffer -> shared_in12 (single copy; also serves as original-frame backup)
    if (!sess->d12.copy_backbuf_to_in(bb0.Get())) return false;

    // 2. Private D3D11 + NVOF synthesizes t=0.5 directly into shared_out11_rtv (0 extra copy!)
    const bool generated = sess->synth.process_frame(sess->d12.shared_in11.Get(),
                                                     sess->d12.shared_out11_rtv.Get());
    observe_gpu_budget(sess, now_sec, real_frame_ms);
    if (!generated) {
        // Ensure D3D12 waits for D3D11's seed copy before Frame #2 overwrites shared_in12
        sess->d12.signal_d3d11_to_d3d12();
        return false; // Frame #1 seeded history
    }

    // 3. Signal fence D3D11 -> D3D12 -> copy shared_out12 to bb0 -> Present midpoint frame
    if (!sess->d12.copy_src12_to_backbuf(sess->d12.shared_out12.Get(), D3D12_RESOURCE_STATE_COMMON,
                                         bb0.Get(), true)) {
        return false;
    }
    HRESULT hr_gen = do_present(gen_sync, gen_flags);
    if (hr_gen == DXGI_ERROR_WAS_STILL_DRAWING) {
        sess->d12.copy_src12_to_backbuf(sess->d12.shared_in12.Get(), D3D12_RESOURCE_STATE_COMMON,
                                        bb0.Get(), false);
        out_hr = do_present(sync_interval, flags);
        return true;
    }
    if (FAILED(hr_gen)) {
        out_hr = hr_gen;
        return true;
    }

    // 4. Restore original real frame directly from shared_in12 into rotated backbuffer -> Present
    const UINT idx1 = sc3->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> bb1;
    if (SUCCEEDED(sc->GetBuffer(idx1, IID_PPV_ARGS(&bb1))) && bb1) {
        sess->d12.copy_src12_to_backbuf(sess->d12.shared_in12.Get(), D3D12_RESOURCE_STATE_COMMON,
                                        bb1.Get(), false);
    }
    out_hr = do_present(sync_interval, flags);
    ++g_nv.generated_frames;
    return true;
}

HRESULT WINAPI hooked_present(IDXGISwapChain* sc, UINT sync_interval, UINT flags) {
    const auto orig = g_nv.present_hook.original_for<PresentFn>(sc);
    if (!orig) return E_UNEXPECTED;
    if (t_in_nvof_present || t_in_nvof_internal) {
        return orig(sc, sync_interval, flags);
    }
    ScopedFlag guard(t_in_nvof_present);
    maybe_boost_render_thread();

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    HRESULT hr = S_OK;
    if (!run_nvof_present_pair(sc, sync_interval, flags, nullptr, hr)) {
        hr = orig(sc, sync_interval, flags);
    }
    QueryPerformanceCounter(&t1);

    if (SUCCEEDED(hr) && (flags & DXGI_PRESENT_TEST) == 0 && g_nv.qpc_freq.QuadPart > 0) {
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                          static_cast<double>(g_nv.qpc_freq.QuadPart);
        SwapChainSession* sess = get_or_create_session(sc, nullptr);
        fm::telemetry::record_present_sample(ms, sess->is_d3d12 ? "D3D12" : "D3D11", sess->hwnd);
    }
    return hr;
}

HRESULT WINAPI hooked_present1(IDXGISwapChain1* sc, UINT sync_interval, UINT flags,
                               const DXGI_PRESENT_PARAMETERS* params) {
    const auto orig = g_nv.present1_hook.original_for<Present1Fn>(sc);
    if (!orig) return E_UNEXPECTED;
    if (t_in_nvof_present || t_in_nvof_internal) {
        return orig(sc, sync_interval, flags, params);
    }
    ScopedFlag guard(t_in_nvof_present);
    maybe_boost_render_thread();

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    HRESULT hr = S_OK;
    if (!run_nvof_present_pair(sc, sync_interval, flags, params, hr)) {
        hr = orig(sc, sync_interval, flags, params);
    }
    QueryPerformanceCounter(&t1);

    if (SUCCEEDED(hr) && (flags & DXGI_PRESENT_TEST) == 0 && g_nv.qpc_freq.QuadPart > 0) {
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                          static_cast<double>(g_nv.qpc_freq.QuadPart);
        SwapChainSession* sess = get_or_create_session(sc, nullptr);
        fm::telemetry::record_present_sample(ms, sess->is_d3d12 ? "D3D12" : "D3D11", sess->hwnd);
    }
    return hr;
}

HRESULT WINAPI hooked_resize_buffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h,
                                     DXGI_FORMAT fmt, UINT flags) {
    const auto orig = g_nv.resize_hook.original_for<ResizeBuffersFn>(sc);
    if (!orig) return E_UNEXPECTED;
    if (sc && !t_in_nvof_internal) {
        std::lock_guard<std::mutex> lk(g_nv.sessions_mu);
        if (auto it = g_nv.sessions.find(sc); it != g_nv.sessions.end() && it->second) {
            std::lock_guard<std::mutex> slk(it->second->mu);
            it->second->reset_resources();
        }
    }
    return orig(sc, count, w, h, fmt, flags);
}

inline bool is_flip_effect(DXGI_SWAP_EFFECT se) noexcept {
    return se == DXGI_SWAP_EFFECT_FLIP_DISCARD || se == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
}

void maybe_tune_d3d11_frame_latency(IUnknown* dev) noexcept {
    const int target = g_nv.cfg.effective_max_frame_latency();
    if (target <= 0 || !dev) return;
    ComPtr<IDXGIDevice1> dxgi1;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dxgi1))) && dxgi1) {
        dxgi1->SetMaximumFrameLatency(static_cast<UINT>(target));
    }
}

void attach_swapchain(IDXGISwapChain* sc, IUnknown* dev_or_queue) {
    if (!sc) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc)) || desc.BufferDesc.Width < 320 || desc.BufferDesc.Height < 240) {
        return;
    }

    SwapChainSession* sess = get_or_create_session(sc, dev_or_queue);
    FM_LOG_INF("[Checklist 5/6] NVOF observed %s SwapChain SC=%p %ux%u fmt=%u swapEffect=%u bufs=%u flags=0x%X",
               sess->is_d3d12 ? "D3D12" : "D3D11", sc,
               desc.BufferDesc.Width, desc.BufferDesc.Height,
               unsigned(desc.BufferDesc.Format), unsigned(desc.SwapEffect),
               desc.BufferCount, desc.Flags);

    void** vtbl = *reinterpret_cast<void***>(sc);
    if (!vtbl) return;
    // Patch COM vtable slots directly so inline hookers (e.g. RTSSHooks64.dll) cannot overwrite our Present hook
    g_nv.present_hook.install(vtbl, 8, reinterpret_cast<void*>(&hooked_present));
    g_nv.resize_hook.install(vtbl, 13, reinterpret_cast<void*>(&hooked_resize_buffers));
    ComPtr<IDXGISwapChain1> sc1;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1) {
        void** vtbl1 = *reinterpret_cast<void***>(sc1.Get());
        if (vtbl1) {
            g_nv.present1_hook.install(vtbl1, 22, reinterpret_cast<void*>(&hooked_present1));
        }
    }
}

HRESULT WINAPI hooked_create_sc(IDXGIFactory* self, IUnknown* dev,
                                DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** pp_sc) {
    DXGI_SWAP_CHAIN_DESC mod{};
    bool promoted = false;
    ComPtr<ID3D11Device> d11;
    if (desc && !t_in_nvof_internal && g_nv.cfg.effective_triple_buffering() &&
        desc->BufferDesc.Width >= 320 && desc->BufferDesc.Height >= 240 &&
        is_flip_effect(desc->SwapEffect) && desc->BufferCount == 2 &&
        (desc->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) == 0 &&
        dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d11)))) {
        mod = *desc;
        mod.BufferCount = 3;
        promoted = true;
    }
    HRESULT hr = g_nv.orig_create_sc(self, dev, promoted ? &mod : desc, pp_sc);
    if (promoted && FAILED(hr)) {
        promoted = false;
        hr = g_nv.orig_create_sc(self, dev, desc, pp_sc);
    }
    if (!t_in_nvof_internal && SUCCEEDED(hr) && pp_sc && *pp_sc) {
        ScopedFlag guard(t_in_nvof_internal);
        if (promoted) {
            FM_LOG_INF("[NVOF] Promoted D3D11 Flip-Model SwapChain BufferCount 2 -> 3.");
        }
        if (d11) maybe_tune_d3d11_frame_latency(dev);
        attach_swapchain(*pp_sc, dev);
    }
    return hr;
}

HRESULT WINAPI hooked_create_sc_hwnd(IDXGIFactory2* self, IUnknown* dev, HWND hwnd,
                                     const DXGI_SWAP_CHAIN_DESC1* desc,
                                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs_desc,
                                     IDXGIOutput* out, IDXGISwapChain1** pp_sc) {
    DXGI_SWAP_CHAIN_DESC1 mod{};
    bool promoted = false;
    ComPtr<ID3D11Device> d11;
    if (desc && !t_in_nvof_internal && g_nv.cfg.effective_triple_buffering() &&
        desc->Width >= 320 && desc->Height >= 240 &&
        is_flip_effect(desc->SwapEffect) && desc->BufferCount == 2 &&
        (desc->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) == 0 &&
        dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d11)))) {
        mod = *desc;
        mod.BufferCount = 3;
        promoted = true;
    }
    HRESULT hr = g_nv.orig_create_sc_hwnd(self, dev, hwnd, promoted ? &mod : desc, fs_desc, out, pp_sc);
    if (promoted && FAILED(hr)) {
        promoted = false;
        hr = g_nv.orig_create_sc_hwnd(self, dev, hwnd, desc, fs_desc, out, pp_sc);
    }
    if (!t_in_nvof_internal && SUCCEEDED(hr) && pp_sc && *pp_sc) {
        ScopedFlag guard(t_in_nvof_internal);
        if (promoted) {
            FM_LOG_INF("[NVOF] Promoted D3D11 Flip-Model SwapChain BufferCount 2 -> 3.");
        }
        if (d11) maybe_tune_d3d11_frame_latency(dev);
        attach_swapchain(*pp_sc, dev);
    }
    return hr;
}

HRESULT WINAPI hooked_d3d11_create_dev(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE drv_type, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT num_levels, UINT sdk_ver,
    ID3D11Device** pp_dev, D3D_FEATURE_LEVEL* out_level, ID3D11DeviceContext** pp_ctx) {
    const HRESULT hr = g_nv.orig_d3d11_create_dev(
        adapter, drv_type, sw, flags, levels, num_levels, sdk_ver, pp_dev, out_level, pp_ctx);
    if (!t_in_nvof_internal && SUCCEEDED(hr) && pp_dev && *pp_dev) {
        maybe_tune_d3d11_frame_latency(*pp_dev);
    }
    return hr;
}

HRESULT WINAPI hooked_d3d11_create_dev_sc(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE drv_type, HMODULE sw, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT num_levels, UINT sdk_ver,
    const DXGI_SWAP_CHAIN_DESC* sc_desc, IDXGISwapChain** pp_sc,
    ID3D11Device** pp_dev, D3D_FEATURE_LEVEL* out_level, ID3D11DeviceContext** pp_ctx) {
    DXGI_SWAP_CHAIN_DESC mod{};
    bool promoted = false;
    if (sc_desc && !t_in_nvof_internal && g_nv.cfg.effective_triple_buffering() &&
        sc_desc->BufferDesc.Width >= 320 && sc_desc->BufferDesc.Height >= 240 &&
        is_flip_effect(sc_desc->SwapEffect) && sc_desc->BufferCount == 2 &&
        (sc_desc->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) == 0) {
        mod = *sc_desc;
        mod.BufferCount = 3;
        promoted = true;
    }
    HRESULT hr = g_nv.orig_d3d11_create_sc(
        adapter, drv_type, sw, flags, levels, num_levels, sdk_ver,
        promoted ? &mod : sc_desc, pp_sc, pp_dev, out_level, pp_ctx);
    if (promoted && FAILED(hr)) {
        promoted = false;
        hr = g_nv.orig_d3d11_create_sc(
            adapter, drv_type, sw, flags, levels, num_levels, sdk_ver,
            sc_desc, pp_sc, pp_dev, out_level, pp_ctx);
    }
    if (!t_in_nvof_internal && SUCCEEDED(hr) && pp_sc && *pp_sc) {
        ScopedFlag guard(t_in_nvof_internal);
        if (promoted) {
            FM_LOG_INF("[NVOF] Promoted D3D11 Flip-Model SwapChain BufferCount 2 -> 3.");
        }
        if (pp_dev && *pp_dev) maybe_tune_d3d11_frame_latency(*pp_dev);
        attach_swapchain(*pp_sc, pp_dev ? *pp_dev : nullptr);
    }
    return hr;
}

HMODULE WINAPI hooked_load_library_ex_w(LPCWSTR lib_name, HANDLE file, DWORD flags) {
    HMODULE mod = g_nv.orig_load_lib_ex_w(lib_name, file, flags);
    if (!mod || !lib_name || !g_nv.cfg.enable_vulkan) return mod;

    const wchar_t* s1 = std::wcsrchr(lib_name, L'\\');
    const wchar_t* s2 = std::wcsrchr(lib_name, L'/');
    const wchar_t* slash = (s1 && s2) ? ((s1 > s2) ? s1 : s2) : (s1 ? s1 : s2);
    const wchar_t* base = slash ? slash + 1 : lib_name;
    if (_wcsicmp(base, L"vulkan-1.dll") == 0) {
        fm::nvof_vk::on_module_loaded(mod);
    }
    return mod;
}

bool install_dxgi_hooks() {
    if (g_nv.factory_hooked.exchange(true)) return true;

    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi) dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto fn_cf1 = dxgi ? reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    if (!fn_cf1) {
        FM_LOG_ERR("[NVOF] CreateDXGIFactory1 missing.");
        return false;
    }

    ComPtr<IDXGIFactory2> f2;
    if (FAILED(fn_cf1(IID_PPV_ARGS(&f2))) || !f2) return false;
    void** vtbl = *reinterpret_cast<void***>(f2.Get());
    if (!vtbl) return false;

    if (vtbl[10] && MH_CreateHook(vtbl[10], reinterpret_cast<void*>(&hooked_create_sc),
                                  reinterpret_cast<void**>(&g_nv.orig_create_sc)) == MH_OK) {
        MH_EnableHook(vtbl[10]);
    }
    if (vtbl[15] && MH_CreateHook(vtbl[15], reinterpret_cast<void*>(&hooked_create_sc_hwnd),
                                  reinterpret_cast<void**>(&g_nv.orig_create_sc_hwnd)) == MH_OK) {
        MH_EnableHook(vtbl[15]);
    }

    HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
    if (!d3d11) d3d11 = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (d3d11) {
        if (void* fn = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDevice"))) {
            if (MH_CreateHook(fn, reinterpret_cast<void*>(&hooked_d3d11_create_dev),
                              reinterpret_cast<void**>(&g_nv.orig_d3d11_create_dev)) == MH_OK) {
                MH_EnableHook(fn);
            }
        }
        if (void* fn = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"))) {
            if (MH_CreateHook(fn, reinterpret_cast<void*>(&hooked_d3d11_create_dev_sc),
                              reinterpret_cast<void**>(&g_nv.orig_d3d11_create_sc)) == MH_OK) {
                MH_EnableHook(fn);
            }
        }
    }
    return true;
}

} // namespace

bool initialize(const fm::config::Config& cfg, const fm::gpu::ProbeResult& gpu) {
    g_nv.cfg = cfg;
    g_nv.gpu = gpu;
    QueryPerformanceFrequency(&g_nv.qpc_freq);

    if (!NvofSession::runtime_available()) {
        set_summary("nvof_runtime_unavailable");
        return false;
    }
    if (!NvofSynthesizer::compile_shaders_once()) {
        set_summary("nvof_shader_compile_failed");
        return false;
    }

    const MH_STATUS mh_st = MH_Initialize();
    if (mh_st != MH_OK && mh_st != MH_ERROR_ALREADY_INITIALIZED) {
        FM_LOG_ERR("[NVOF] MinHook initialization failed.");
        set_summary("nvof_minhook_failed");
        return false;
    }

    if (!install_dxgi_hooks()) {
        set_summary("nvof_dxgi_hook_failed");
        return false;
    }

    if (cfg.enable_vulkan) {
        const bool want_timing = cfg.hud_enabled || (cfg.periodic_stats_seconds > 0);
        fm::nvof_vk::initialize(want_timing, cfg);
        HMODULE loader_mod = GetModuleHandleW(L"kernelbase.dll");
        void* loader_fn = loader_mod ? reinterpret_cast<void*>(GetProcAddress(loader_mod, "LoadLibraryExW")) : nullptr;
        if (!loader_fn) {
            loader_mod = GetModuleHandleW(L"kernel32.dll");
            loader_fn = loader_mod ? reinterpret_cast<void*>(GetProcAddress(loader_mod, "LoadLibraryExW")) : nullptr;
        }
        if (loader_fn &&
            MH_CreateHook(loader_fn, reinterpret_cast<void*>(&hooked_load_library_ex_w),
                          reinterpret_cast<void**>(&g_nv.orig_load_lib_ex_w)) == MH_OK) {
            MH_EnableHook(loader_fn);
        }
    }

    set_summary("nvof_ready");
    FM_LOG_INF("[Checklist 4/6] NVOF+HLSL backend READY (Mode=%s FlowRes=%s FlowQual=%s Budget=%d%%; DX11+DX12+Vulkan!).",
               fm::config::quality_mode_name(cfg.quality_mode),
               fm::config::nvof_flow_res_name(cfg.nvof_flow_res),
               fm::config::nvof_flow_quality_name(cfg.nvof_flow_quality),
               cfg.nvof_gpu_budget_percent);
    return true;
}

void shutdown() {
    fm::nvof_vk::shutdown();
    g_nv.present_hook.restore_all();
    g_nv.present1_hook.restore_all();
    g_nv.resize_hook.restore_all();
    {
        std::lock_guard<std::mutex> lk(g_nv.sessions_mu);
        for (auto& kv : g_nv.sessions) {
            if (kv.second) kv.second->reset_resources();
        }
        g_nv.sessions.clear();
    }
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

void fill_status(fm::abi::RuntimeStatus& status) {
    status.swapchain_wrapped = (g_nv.active_confirmed.load() || fm::nvof_vk::is_active()) ? 1u : 0u;
    status.cuda_modules_rewritten = g_nv.generated_frames.load() + fm::nvof_vk::generated_frames();
    strncpy_s(status.state_summary, sizeof(status.state_summary), g_nv.summary, _TRUNCATE);
}

} // namespace fm::nvof
