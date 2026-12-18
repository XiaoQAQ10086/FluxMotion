#include "backends/driver_ai/d3d11_bridge.hpp"

#include "common/jsonl_logger.hpp"

#include <array>

namespace fm::driver_ai {

namespace {

D3D12_RESOURCE_BARRIER make_barrier(ID3D12Resource* res,
                                    D3D12_RESOURCE_STATES before,
                                    D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

} // namespace

D3D11Bridge::~D3D11Bridge() { reset(); }

DXGI_FORMAT D3D11Bridge::to_linear_format(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

HRESULT D3D11Bridge::wait_d3d12_inflight(std::uint64_t target) {
    if (target == 0 || !frame_fence12_ || !frame_event_) return S_OK;
    if (frame_fence12_->GetCompletedValue() >= target) return S_OK;
    const HRESULT hr = frame_fence12_->SetEventOnCompletion(target, frame_event_);
    if (FAILED(hr)) return hr;
    const DWORD w = WaitForSingleObject(frame_event_, 500);
    return (w == WAIT_OBJECT_0) ? S_OK : HRESULT_FROM_WIN32(WAIT_TIMEOUT);
}

HRESULT D3D11Bridge::wait_d3d11_fallback_copy() {
    if (!ctx11_ || !copy_query11_) return E_UNEXPECTED;
    ctx11_->End(copy_query11_.Get());
    ctx11_->Flush();
    const ULONGLONG start = GetTickCount64();
    for (unsigned polls = 0;; ++polls) {
        const HRESULT hr = ctx11_->GetData(copy_query11_.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_OK) return S_OK;
        if (FAILED(hr)) return hr;
        if (GetTickCount64() - start >= 500) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        if (polls < 32) SwitchToThread();
        else Sleep(1);
    }
}

void D3D11Bridge::reset() {
    if (frame_fence_val_ > 0 && FAILED(wait_d3d12_inflight(frame_fence_val_))) {
        // GPU did not drain safely; detach so we never destroy in-flight GPU objects
        device11_.Detach(); ctx11_.Detach(); ctx11_4_.Detach();
        shared11_.Detach(); resolve11_.Detach(); shared_fence11_.Detach(); copy_query11_.Detach();
        device12_.Detach(); queue12_.Detach();
        for (UINT i = 0; i < kAllocSlots; ++i) alloc12_[i].Detach();
        list12_.Detach(); shared12_.Detach(); shared_fence12_.Detach(); frame_fence12_.Detach();
        shadow_.Detach();
        frame_event_ = nullptr;
        active_ = false;
        permanently_failed_ = true;
        return;
    }
    if (frame_event_) {
        CloseHandle(frame_event_);
        frame_event_ = nullptr;
    }
    shadow_.Reset();
    frame_fence12_.Reset();
    shared_fence12_.Reset();
    shared12_.Reset();
    list12_.Reset();
    for (UINT i = 0; i < kAllocSlots; ++i) {
        alloc12_[i].Reset();
        slot_fence_val_[i] = 0;
    }
    queue12_.Reset();
    device12_.Reset();
    copy_query11_.Reset();
    shared_fence11_.Reset();
    resolve11_.Reset();
    shared11_.Reset();
    ctx11_4_.Reset();
    ctx11_.Reset();
    device11_.Reset();

    active_ = false;
    using_shared_fence_ = false;
    tearing_supported_ = false;
    hwnd_ = nullptr;
    width_ = height_ = 0;
    source_format_ = DXGI_FORMAT_UNKNOWN;
    shared_fence_val_ = 0;
    frame_fence_val_ = 0;
    slot_idx_ = 0;
}

bool D3D11Bridge::create_shared_resources(IDXGISwapChain* source, DXGI_FORMAT linear_fmt) {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_buf;
    HRESULT hr = source->GetBuffer(0, IID_PPV_ARGS(&src_buf));
    if (FAILED(hr)) return false;

    D3D11_TEXTURE2D_DESC td{};
    src_buf->GetDesc(&td);

    // D3D12 owns the shared texture; open NT handle in D3D11 for zero-copy GPU transfer
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = hp.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = td.Width;
    rd.Height = td.Height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = linear_fmt;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    hr = device12_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd,
                                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&shared12_));
    if (FAILED(hr)) {
        FM_LOG_ERR("[D3D11Bridge] CreateCommittedResource(shared) failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    HANDLE tex_handle = nullptr;
    hr = device12_->CreateSharedHandle(shared12_.Get(), nullptr, GENERIC_ALL, nullptr, &tex_handle);
    if (FAILED(hr) || !tex_handle) return false;

    Microsoft::WRL::ComPtr<ID3D11Device1> d11_1;
    hr = device11_.As(&d11_1);
    if (SUCCEEDED(hr)) {
        hr = d11_1->OpenSharedResource1(tex_handle, IID_PPV_ARGS(&shared11_));
    }
    CloseHandle(tex_handle);
    if (FAILED(hr)) {
        FM_LOG_ERR("[D3D11Bridge] OpenSharedResource1 failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    // If source backbuffer uses MSAA, allocate a single-sample resolve target on D3D11
    if (td.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC rdesc = td;
        rdesc.Format = linear_fmt;
        rdesc.SampleDesc = {1, 0};
        rdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        rdesc.Usage = D3D11_USAGE_DEFAULT;
        rdesc.CPUAccessFlags = 0;
        rdesc.MiscFlags = 0;
        if (FAILED(device11_->CreateTexture2D(&rdesc, nullptr, &resolve11_))) {
            return false;
        }
    }

    // Zero-CPU-stall GPU-side cross-API shared fence (D3D11.4 <-> D3D12)
    using_shared_fence_ = false;
    if (use_shared_fence_) {
        Microsoft::WRL::ComPtr<ID3D11Device5> d11_5;
        if (SUCCEEDED(device11_.As(&d11_5)) && SUCCEEDED(ctx11_.As(&ctx11_4_))) {
            hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence12_));
            if (SUCCEEDED(hr)) {
                HANDLE f_handle = nullptr;
                hr = device12_->CreateSharedHandle(shared_fence12_.Get(), nullptr, GENERIC_ALL, nullptr, &f_handle);
                if (SUCCEEDED(hr) && f_handle) {
                    hr = d11_5->OpenSharedFence(f_handle, IID_PPV_ARGS(&shared_fence11_));
                    CloseHandle(f_handle);
                    if (SUCCEEDED(hr)) {
                        using_shared_fence_ = true;
                    }
                }
            }
        }
    }
    if (!using_shared_fence_) {
        shared_fence11_.Reset();
        shared_fence12_.Reset();
        ctx11_4_.Reset();
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        if (FAILED(device11_->CreateQuery(&qd, &copy_query11_))) return false;
    }

    for (UINT i = 0; i < kAllocSlots; ++i) {
        if (FAILED(device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc12_[i])))) {
            return false;
        }
    }
    if (FAILED(device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc12_[0].Get(), nullptr, IID_PPV_ARGS(&list12_)))) {
        return false;
    }
    if (FAILED(list12_->Close())) return false;
    if (FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&frame_fence12_)))) return false;
    frame_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return frame_event_ != nullptr;
}

bool D3D11Bridge::initialize(IDXGISwapChain* source, const DXGI_SWAP_CHAIN_DESC& desc) {
    reset();
    if (permanently_failed_) return false;
    if (!desc.Windowed || !desc.OutputWindow) return false;
    if (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) {
        return false; // Cannot bind a second Flip-Model swapchain to the same HWND (E_ACCESSDENIED)
    }
    if (desc.BufferDesc.Width < 320 || desc.BufferDesc.Height < 240) return false;

    const DXGI_FORMAT linear_fmt = to_linear_format(desc.BufferDesc.Format);
    if (linear_fmt == DXGI_FORMAT_UNKNOWN) {
        FM_LOG_INF("[D3D11Bridge] Unsupported format %u; keeping native D3D11 Present.", unsigned(desc.BufferDesc.Format));
        return false;
    }

    if (FAILED(source->GetDevice(IID_PPV_ARGS(&device11_)))) return false;
    device11_->GetImmediateContext(&ctx11_);
    if (!ctx11_) return false;

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_dev;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adesc{};
    if (FAILED(device11_.As(&dxgi_dev)) || FAILED(dxgi_dev->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&adesc)) || adesc.VendorId != 0x10DEu) {
        return false;
    }

    using D3D12CreateDeviceFn = HRESULT (WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using CreateDXGIFactory1Fn = HRESULT (WINAPI*)(REFIID, void**);

    HMODULE d3d12_mod = GetModuleHandleW(L"d3d12.dll");
    if (!d3d12_mod) d3d12_mod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto fn_d3d12_create = d3d12_mod
        ? reinterpret_cast<D3D12CreateDeviceFn>(GetProcAddress(d3d12_mod, "D3D12CreateDevice"))
        : nullptr;
    if (!fn_d3d12_create) return false;

    HRESULT hr = fn_d3d12_create(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12_));
    if (FAILED(hr)) return false;

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device12_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue12_)))) return false;

    HMODULE dxgi_mod = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi_mod) dxgi_mod = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto fn_create_factory1 = dxgi_mod
        ? reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgi_mod, "CreateDXGIFactory1"))
        : nullptr;
    if (!fn_create_factory1) return false;

    Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
    if (FAILED(fn_create_factory1(IID_PPV_ARGS(&factory2)))) return false;

    tearing_supported_ = false;
    if (allow_tearing_) {
        Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
        BOOL allow = FALSE;
        if (SUCCEEDED(factory2.As(&factory5)) &&
            SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) {
            tearing_supported_ = (allow == TRUE);
        }
    }

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = desc.BufferDesc.Width;
    sd.Height = desc.BufferDesc.Height;
    sd.Format = linear_fmt;
    sd.SampleDesc = {1, 0};
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3; // Triple-buffered flip-discard for smooth pacing without GPU stalls
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    sd.Flags = tearing_supported_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
    hr = factory2->CreateSwapChainForHwnd(queue12_.Get(), desc.OutputWindow, &sd, nullptr, nullptr, &sc1);
    if (FAILED(hr)) {
        FM_LOG_ERR("[D3D11Bridge] CreateSwapChainForHwnd(shadow) failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    if (FAILED(sc1.As(&shadow_))) return false;
    if (!create_shared_resources(source, linear_fmt)) return false;

    hwnd_ = desc.OutputWindow;
    width_ = desc.BufferDesc.Width;
    height_ = desc.BufferDesc.Height;
    source_format_ = desc.BufferDesc.Format;
    active_ = true;

    FM_LOG_INF("[D3D11Bridge] Active %ux%u fmt=%u->%u sync=%s tearing=%d",
               width_, height_, unsigned(source_format_), unsigned(linear_fmt),
               using_shared_fence_ ? "GPU-SharedFence(zero-stall)" : "CPU-QueryFallback",
               tearing_supported_ ? 1 : 0);
    return true;
}

HRESULT D3D11Bridge::prepare_and_present(IDXGISwapChain* source, UINT sync_interval, UINT flags) {
    if (permanently_failed_ || !source) return DXGI_ERROR_UNSUPPORTED;

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(source->GetDesc(&desc))) return DXGI_ERROR_INVALID_CALL;
    if (!desc.Windowed || !desc.OutputWindow) {
        if (active_) reset();
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (!active_ || desc.OutputWindow != hwnd_ || desc.BufferDesc.Width != width_ ||
        desc.BufferDesc.Height != height_ || desc.BufferDesc.Format != source_format_) {
        if (!initialize(source, desc)) {
            reset();
            permanently_failed_ = true;
            return DXGI_ERROR_UNSUPPORTED;
        }
    }

    // Triple-buffered command allocator ring matching shadow_->BufferCount = 3 -> zero CPU stall
    const UINT cur_slot = slot_idx_ % kAllocSlots;
    if (FAILED(wait_d3d12_inflight(slot_fence_val_[cur_slot]))) {
        reset();
        permanently_failed_ = true;
        return DXGI_ERROR_DEVICE_RESET;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_buf;
    if (FAILED(source->GetBuffer(0, IID_PPV_ARGS(&src_buf)))) return DXGI_ERROR_UNSUPPORTED;

    if (resolve11_) {
        ctx11_->ResolveSubresource(resolve11_.Get(), 0, src_buf.Get(), 0, to_linear_format(source_format_));
        ctx11_->CopyResource(shared11_.Get(), resolve11_.Get());
    } else {
        ctx11_->CopyResource(shared11_.Get(), src_buf.Get());
    }

    if (using_shared_fence_) {
        // Pure GPU-side handoff: D3D11 signals shared fence -> D3D12 queue waits on GPU! Zero CPU stall!
        ++shared_fence_val_;
        if (FAILED(ctx11_4_->Signal(shared_fence11_.Get(), shared_fence_val_))) {
            reset();
            permanently_failed_ = true;
            return DXGI_ERROR_DEVICE_RESET;
        }
        ctx11_->Flush();
        if (FAILED(queue12_->Wait(shared_fence12_.Get(), shared_fence_val_))) {
            reset();
            permanently_failed_ = true;
            return DXGI_ERROR_DEVICE_RESET;
        }
    } else {
        if (FAILED(wait_d3d11_fallback_copy())) {
            reset();
            permanently_failed_ = true;
            return DXGI_ERROR_DEVICE_RESET;
        }
    }

    auto& alloc = alloc12_[cur_slot];
    if (FAILED(alloc->Reset()) || FAILED(list12_->Reset(alloc.Get(), nullptr))) {
        reset();
        permanently_failed_ = true;
        return DXGI_ERROR_DEVICE_RESET;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> dst_buf;
    if (FAILED(shadow_->GetBuffer(shadow_->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&dst_buf)))) {
        reset();
        permanently_failed_ = true;
        return DXGI_ERROR_DEVICE_RESET;
    }

    const std::array<D3D12_RESOURCE_BARRIER, 2> pre = {
        make_barrier(shared12_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
        make_barrier(dst_buf.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    list12_->ResourceBarrier(static_cast<UINT>(pre.size()), pre.data());
    list12_->CopyResource(dst_buf.Get(), shared12_.Get());
    const std::array<D3D12_RESOURCE_BARRIER, 2> post = {
        make_barrier(dst_buf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT),
        make_barrier(shared12_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON)
    };
    list12_->ResourceBarrier(static_cast<UINT>(post.size()), post.data());
    if (FAILED(list12_->Close())) {
        reset();
        permanently_failed_ = true;
        return DXGI_ERROR_DEVICE_RESET;
    }

    ID3D12CommandList* lists[] = {list12_.Get()};
    queue12_->ExecuteCommandLists(1, lists);

    UINT present_flags = 0;
    if (sync_interval == 0 && tearing_supported_ && (flags & DXGI_PRESENT_TEST) == 0) {
        present_flags |= DXGI_PRESENT_ALLOW_TEARING;
    }
    const HRESULT phr = shadow_->Present(sync_interval, present_flags);

    ++frame_fence_val_;
    queue12_->Signal(frame_fence12_.Get(), frame_fence_val_);
    slot_fence_val_[cur_slot] = frame_fence_val_;
    slot_idx_ = (cur_slot + 1u) % kAllocSlots;
    return phr;
}

} // namespace fm::driver_ai
