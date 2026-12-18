#pragma once

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>

namespace fm::driver_ai {

// Zero-CPU-stall D3D11 -> D3D12 shadow swapchain bridge for legacy D3D11 games
// whose swapchains are not natively wrapped by NvPresent64.dll (e.g. DISCARD / tearing / sRGB).
class D3D11Bridge {
public:
    D3D11Bridge() = default;
    ~D3D11Bridge();

    D3D11Bridge(const D3D11Bridge&) = delete;
    D3D11Bridge& operator=(const D3D11Bridge&) = delete;

    void configure(bool use_shared_fence, bool allow_tearing) noexcept {
        use_shared_fence_ = use_shared_fence;
        allow_tearing_ = allow_tearing;
    }

    // Copies source D3D11 backbuffer -> shared texture -> D3D12 shadow swapchain and returns shadow for Present.
    HRESULT prepare_and_present(IDXGISwapChain* source, UINT sync_interval, UINT flags);
    void reset();
    bool active() const noexcept { return active_; }
    bool permanently_failed() const noexcept { return permanently_failed_; }

private:
    bool initialize(IDXGISwapChain* source, const DXGI_SWAP_CHAIN_DESC& desc);
    bool create_shared_resources(IDXGISwapChain* source, DXGI_FORMAT linear_fmt);
    HRESULT wait_d3d12_inflight(std::uint64_t target);
    HRESULT wait_d3d11_fallback_copy();
    static DXGI_FORMAT to_linear_format(DXGI_FORMAT fmt) noexcept;

    bool use_shared_fence_ = true;
    bool allow_tearing_ = true;
    bool active_ = false;
    bool permanently_failed_ = false;
    bool using_shared_fence_ = false;
    bool tearing_supported_ = false;

    HWND hwnd_ = nullptr;
    UINT width_ = 0;
    UINT height_ = 0;
    DXGI_FORMAT source_format_ = DXGI_FORMAT_UNKNOWN;

    Microsoft::WRL::ComPtr<ID3D11Device> device11_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx11_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx11_4_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> shared11_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> resolve11_; // Used if game swapchain has MSAA > 1
    Microsoft::WRL::ComPtr<ID3D11Fence> shared_fence11_;
    Microsoft::WRL::ComPtr<ID3D11Query> copy_query11_;

    static constexpr UINT kAllocSlots = 3;

    Microsoft::WRL::ComPtr<ID3D12Device> device12_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue12_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc12_[kAllocSlots];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list12_;
    Microsoft::WRL::ComPtr<ID3D12Resource> shared12_;
    Microsoft::WRL::ComPtr<ID3D12Fence> shared_fence12_;
    Microsoft::WRL::ComPtr<ID3D12Fence> frame_fence12_;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> shadow_;

    HANDLE frame_event_ = nullptr;
    std::uint64_t shared_fence_val_ = 0;
    std::uint64_t frame_fence_val_ = 0;
    std::uint64_t slot_fence_val_[kAllocSlots] = {0, 0, 0};
    UINT slot_idx_ = 0;
};

} // namespace fm::driver_ai
