#pragma once

#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <memory>

namespace fm::nvof {

// Native D3D11 NVIDIA Optical Flow API 5.0 wrapper (zero static lib dependency).
// Works on RTX 20 (Turing SM 7.5), RTX 30 (Ampere SM 8.6), RTX 40 (Ada), and RTX 50 (Blackwell).
class NvofSession {
public:
    static constexpr DXGI_FORMAT kInputFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    static constexpr DXGI_FORMAT kFlowFormat  = DXGI_FORMAT_R16G16_SINT;
    static constexpr UINT kGridSize = 4;

    NvofSession();
    ~NvofSession();
    NvofSession(const NvofSession&) = delete;
    NvofSession& operator=(const NvofSession&) = delete;

    static bool runtime_available() noexcept;

    // perf_tier: 0 = NV_OF_PERF_LEVEL_SLOW (Parity), 1 = MEDIUM (Balanced/Perf), 2 = FAST (UltraPerformance)
    bool initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                    UINT width, UINT height,
                    ID3D11Texture2D* const input_frames[2],
                    ID3D11Texture2D* const flow_outputs[2],
                    int perf_tier) noexcept;

    // Computes bidirectional flow in a single hardware dispatch:
    //   flow_outputs[0] = prev -> curr (forward)
    //   flow_outputs[1] = curr -> prev (backward)
    HRESULT execute(ID3D11Texture2D* prev_frame, ID3D11Texture2D* curr_frame,
                    ID3D11Texture2D* const flow_outputs[2]) noexcept;

    bool ready() const noexcept;
    void reset() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace fm::nvof
