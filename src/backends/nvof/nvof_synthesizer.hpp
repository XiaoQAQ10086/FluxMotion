#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdint>

#include "backends/nvof/nvof_session.hpp"

namespace fm::nvof {

// Clean-room D3D11 hardware optical flow + dual-mode HLSL frame synthesizer.
// Operates on either the game's D3D11 device (isolated via ID3D11DeviceContextState)
// or a private D3D11 device (for D3D12 cross-API zero-stall interop).
class NvofSynthesizer {
public:
    NvofSynthesizer() = default;
    ~NvofSynthesizer() { reset(); }
    NvofSynthesizer(const NvofSynthesizer&) = delete;
    NvofSynthesizer& operator=(const NvofSynthesizer&) = delete;

    static bool compile_shaders_once() noexcept;

    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                    UINT width, UINT height, DXGI_FORMAT color_format,
                    int perf_tier) noexcept;

    // Captures `src` into current history slot. Returns true if a previous frame exists
    // and `generated_texture()` has been synthesized for midpoint t=0.5.
    bool process_frame(ID3D11Texture2D* src) noexcept;

    ID3D11Texture2D* generated_texture() const noexcept { return generated_.Get(); }
    ID3D11Texture2D* current_original_texture() const noexcept { return color_hist_[curr_slot_].Get(); }

    // Blits `src_tex` onto `dst_tex` (handles format conversion & viewport cleanly)
    bool blit_to_texture(ID3D11Texture2D* src_tex, ID3D11Texture2D* dst_tex) noexcept;

    bool ready() const noexcept { return initialized_ && nvof_.ready(); }
    bool has_history() const noexcept { return has_prev_; }
    UINT width() const noexcept { return width_; }
    UINT height() const noexcept { return height_; }
    int perf_tier() const noexcept { return perf_tier_; }
    DXGI_FORMAT format() const noexcept { return color_format_; }
    std::uint64_t generated_count() const noexcept { return generated_count_; }

    void discard_history() noexcept { has_prev_ = false; }
    void reset() noexcept;

private:
    bool create_device_shaders() noexcept;
    bool create_targets() noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context1_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> fm_state_;
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs_fullscreen_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_blit_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps_synth_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_linear_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb_params_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> of_input_[2];
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> of_input_rtv_[2];
    Microsoft::WRL::ComPtr<ID3D11Texture2D> color_hist_[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> color_hist_srv_[2];
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> color_hist_rtv_[2];

    Microsoft::WRL::ComPtr<ID3D11Texture2D> flow_tex_[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flow_srv_[2];

    Microsoft::WRL::ComPtr<ID3D11Texture2D> generated_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> generated_srv_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> generated_rtv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> resolve_tmp_;

    NvofSession nvof_;

    UINT width_ = 0;
    UINT height_ = 0;
    DXGI_FORMAT color_format_ = DXGI_FORMAT_R8G8B8A8_UNORM;
    int perf_tier_ = 0;
    bool high_quality_ = true;
    bool initialized_ = false;
    bool has_prev_ = false;
    int curr_slot_ = 0;
    std::uint64_t generated_count_ = 0;
};

} // namespace fm::nvof
