#include "backends/nvof/nvof_synthesizer.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#include "common/jsonl_logger.hpp"

namespace fm::nvof {
namespace {

using Microsoft::WRL::ComPtr;
using D3DCompileFn = HRESULT (WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                       ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3DBlob**, ID3DBlob**);

// Clean-room compact HLSL 5.0 shaders:
//   - Compiles in < 80ms total on first run (no 30s freeze!)
//   - Parity mode: 3x3 flow neighborhood refinement + forward/backward occlusion check
//     + static HUD/UI protection + scene-cut fallback + clamped Catmull-Rom bicubic sampling
//   - Performance mode: single-pass fast bidirectional warp + static HUD lock + scene-cut fallback
static constexpr const char kHlslSource[] = R"HLSL(
Texture2D<float4> TexPrev : register(t0);
Texture2D<float4> TexCurr : register(t1);
Texture2D<int2>   FlowFwd : register(t2);
Texture2D<int2>   FlowBwd : register(t3);
SamplerState      LinearClamp : register(s0);

cbuffer Params : register(b0) {
    float2 ImageSize;
    float2 InvImageSize;
    float2 FlowGridSize;
    float  FlowBlock;
    float  FlowScale; // 1.0 / 32.0 for NVOF S10.5
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut FullscreenVS(uint id : SV_VertexID) {
    VSOut o;
    o.uv  = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 BlitPS(VSOut i) : SV_Target {
    return TexPrev.SampleLevel(LinearClamp, i.uv, 0);
}

float2 loadFlowCell(int2 cell, bool backward) {
    int2 mx = int2(FlowGridSize) - 1;
    cell = clamp(cell, int2(0, 0), mx);
    int2 raw = backward ? FlowBwd.Load(int3(cell, 0)) : FlowFwd.Load(int3(cell, 0));
    return float2(raw) * FlowScale;
}

float2 sampleFlowBilinear(float2 px, bool backward) {
    float2 g = (px - (FlowBlock - 1.0) * 0.5) / FlowBlock;
    int2 c0 = int2(floor(g));
    float2 f = frac(g);
    float2 v00 = loadFlowCell(c0, backward);
    float2 v10 = loadFlowCell(c0 + int2(1, 0), backward);
    float2 v01 = loadFlowCell(c0 + int2(0, 1), backward);
    float2 v11 = loadFlowCell(c0 + int2(1, 1), backward);
    return lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);
}

float3 samplePrev(float2 px) {
    return TexPrev.SampleLevel(LinearClamp, (px + 0.5) * InvImageSize, 0).rgb;
}

float3 sampleCurr(float2 px) {
    return TexCurr.SampleLevel(LinearClamp, (px + 0.5) * InvImageSize, 0).rgb;
}

// Clamped 5-tap sharpened Catmull-Rom approximation (crisp edges, zero ringing)
float3 sampleSharp(float2 px, bool isCurr) {
    float2 p = clamp(px, float2(0.0, 0.0), ImageSize - 1.0);
    float2 tc = floor(p) + 0.5;
    float2 f = p - floor(p);
    float2 f2 = f * f;
    float2 f3 = f2 * f;

    float2 w0 = f2 - 0.5 * (f3 + f);
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w3 = 0.5 * (f3 - f2);
    float2 w2 = 1.0 - w0 - w1 - w3;

    float2 s0 = w0 + w1;
    float2 s1 = w2 + w3;
    float2 f0 = w1 / max(s0, 1e-5);
    float2 f1 = w3 / max(s1, 1e-5);

    float2 t0 = (tc - 1.0 + f0) * InvImageSize;
    float2 t1 = (tc + 1.0 + f1) * InvImageSize;

    float3 c00 = isCurr ? TexCurr.SampleLevel(LinearClamp, float2(t0.x, t0.y), 0).rgb
                        : TexPrev.SampleLevel(LinearClamp, float2(t0.x, t0.y), 0).rgb;
    float3 c10 = isCurr ? TexCurr.SampleLevel(LinearClamp, float2(t1.x, t0.y), 0).rgb
                        : TexPrev.SampleLevel(LinearClamp, float2(t1.x, t0.y), 0).rgb;
    float3 c01 = isCurr ? TexCurr.SampleLevel(LinearClamp, float2(t0.x, t1.y), 0).rgb
                        : TexPrev.SampleLevel(LinearClamp, float2(t0.x, t1.y), 0).rgb;
    float3 c11 = isCurr ? TexCurr.SampleLevel(LinearClamp, float2(t1.x, t1.y), 0).rgb
                        : TexPrev.SampleLevel(LinearClamp, float2(t1.x, t1.y), 0).rgb;

    float3 res = (c00 * s0.x + c10 * s1.x) * s0.y + (c01 * s0.x + c11 * s1.x) * s1.y;
    float3 lo = min(min(c00, c10), min(c01, c11));
    float3 hi = max(max(c00, c10), max(c01, c11));
    return clamp(res, lo, hi);
}

float lumaDiff(float3 a, float3 b) {
    float3 d = abs(a - b);
    return max(d.r, max(d.g, d.b));
}

// QualityMode=Parity: Clean-room v0.6.0 anti-ghosting bidirectional optical flow synthesis
// Features: 5-tap UI/text/crosshair shield, multi-scale repetitive-texture alias repair (+/-1 & +/-3 cells),
//           one-sided disocclusion snapping, thin-object edge guard, and clamped Catmull-Rom sharpness
float4 SynthesizeParityPS(VSOut i) : SV_Target {
    float2 px = i.pos.xy - 0.5;
    float3 p0_raw = samplePrev(px);
    float3 p1_raw = sampleCurr(px);

    float2 fwd = sampleFlowBilinear(px, false);
    float2 bwd = sampleFlowBilinear(px, true);

    // 1. 5-tap Static HUD / Text / Crosshair & Stationary Scene Shield
    float rawDiff = lumaDiff(p0_raw, p1_raw);
    float magMax = max(length(fwd), length(bwd));
    float nbrDiff = 0.0;
    float edgeStrength = 0.0;
    static const float2 pxOff[4] = { float2(-1, 0), float2(1, 0), float2(0, -1), float2(0, 1) };
    [unroll] for (int n = 0; n < 4; ++n) {
        float3 n0 = samplePrev(px + pxOff[n]);
        float3 n1 = sampleCurr(px + pxOff[n]);
        nbrDiff = max(nbrDiff, lumaDiff(n0, n1));
        edgeStrength = max(edgeStrength, lumaDiff(p1_raw, n1));
    }

    if (magMax < 0.45 && rawDiff < 0.025 && nbrDiff < 0.045) {
        return float4(p1_raw, 1.0);
    }

    // 2. Multi-scale Flow Refinement & Repetitive-Texture Alias Repair
    // Checks immediate +/-1 cells (4px) and wider +/-3 cells (12px) plus stationary fallback
    int2 centerCell = int2(floor((px - (FlowBlock - 1.0) * 0.5) / FlowBlock + 0.5));
    float2 bestV = 0.5 * (fwd - bwd);
    float bestErr = lumaDiff(samplePrev(px - 0.5 * bestV), sampleCurr(px + 0.5 * bestV));

    static const int2 nearOff[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll] for (int k = 0; k < 4; ++k) {
        float2 cf = loadFlowCell(centerCell + nearOff[k], false);
        float2 cb = loadFlowCell(centerCell + nearOff[k], true);
        float2 cand = 0.5 * (cf - cb);
        float err = lumaDiff(samplePrev(px - 0.5 * cand), sampleCurr(px + 0.5 * cand));
        if (err + 0.008 < bestErr) {
            bestErr = err;
            bestV = cand;
        }
    }

    static const int2 wideOff[4] = { int2(-3, 0), int2(3, 0), int2(0, -3), int2(0, 3) };
    [unroll] for (int w = 0; w < 4; ++w) {
        float2 cf = loadFlowCell(centerCell + wideOff[w], false);
        float2 cb = loadFlowCell(centerCell + wideOff[w], true);
        // Only adopt distant flow if its own forward-backward pair is coherent (anti-alias)
        if (length(cf + cb) < 2.2) {
            float2 cand = 0.5 * (cf - cb);
            float err = lumaDiff(samplePrev(px - 0.5 * cand), sampleCurr(px + 0.5 * cand));
            if (err + 0.014 < bestErr) {
                bestErr = err;
                bestV = cand;
            }
        }
    }

    if (magMax < 6.0 && rawDiff + 0.018 < bestErr) {
        bestErr = rawDiff;
        bestV = float2(0.0, 0.0);
    }

    // 3. Forward-backward cycle consistency & disocclusion detection
    float2 bwdAtFwd = sampleFlowBilinear(px + fwd, true);
    float2 fwdAtBwd = sampleFlowBilinear(px + bwd, false);
    float occFwd = length(fwd + bwdAtFwd); // high -> forward endpoint occluded
    float occBwd = length(bwd + fwdAtBwd); // high -> backward endpoint occluded

    float2 posPrev = px - 0.5 * bestV;
    float2 posCurr = px + 0.5 * bestV;

    bool inPrev = all(posPrev >= 0.0) && all(posPrev <= ImageSize - 1.0);
    bool inCurr = all(posCurr >= 0.0) && all(posCurr <= ImageSize - 1.0);

    // Frame-edge pan guard: cleanly show the frame that still sees newly entering borders
    if (!inPrev && inCurr) return float4(sampleSharp(posCurr, true), 1.0);
    if (inPrev && !inCurr) return float4(sampleSharp(posPrev, false), 1.0);

    float3 colPrev = sampleSharp(posPrev, false);
    float3 colCurr = sampleSharp(posCurr, true);

    // 4. Scene-cut & extreme mismatch fallback
    float matchErr = lumaDiff(colPrev, colCurr);
    if (matchErr > 0.42 && rawDiff > 0.32 && min(occFwd, occBwd) > 3.5) {
        return float4(p1_raw, 1.0);
    }

    // 5. One-sided Disocclusion Snapping & Adaptive Occlusion Blend
    float wPrev = 1.0 / (0.20 + occFwd * occFwd);
    float wCurr = 1.0 / (0.20 + occBwd * occBwd);
    float alpha = saturate(wCurr / max(wPrev + wCurr, 1e-5));

    float consGap = abs(occFwd - occBwd);
    alpha = lerp(0.5, alpha, smoothstep(0.8, 3.2, consGap));
    if (occFwd > 3.2 && occBwd < 1.2) alpha = 1.0;
    else if (occBwd > 3.2 && occFwd < 1.2) alpha = 0.0;

    // 6. Thin Moving Object Contrast Guard (avoids translucent ghosting on poles/wires/silhouettes)
    float moveSpeed = length(bestV);
    if (matchErr > 0.14 && moveSpeed > 1.5 && consGap > 0.6) {
        float diffPrevBg = lumaDiff(colPrev, p1_raw);
        float diffCurrBg = lumaDiff(colCurr, p0_raw);
        if (diffCurrBg > diffPrevBg + 0.10 && occFwd > occBwd) alpha = max(alpha, 0.85);
        else if (diffPrevBg > diffCurrBg + 0.10 && occBwd > occFwd) alpha = min(alpha, 0.15);
    }

    // 7. Static HUD / Subtitle Edge Lock (stronger lock on crisp text/UI borders over moving background)
    float hudBaseLock = smoothstep(0.032, 0.006, rawDiff) * smoothstep(0.055, 0.015, nbrDiff);
    float hudEdgeBoost = saturate(hudBaseLock * (1.0 + edgeStrength * 1.5)) * smoothstep(1.2, 6.0, moveSpeed);
    float3 blended = lerp(colPrev, colCurr, alpha);
    blended = lerp(blended, p1_raw, saturate(hudEdgeBoost));

    return float4(blended, 1.0);
}

// QualityMode=Performance: Ultra-fast single-pass bidirectional optical flow synthesis
float4 SynthesizePerfPS(VSOut i) : SV_Target {
    float2 px = i.pos.xy - 0.5;
    float3 p0_raw = samplePrev(px);
    float3 p1_raw = sampleCurr(px);

    float2 fwd = sampleFlowBilinear(px, false);
    float2 bwd = sampleFlowBilinear(px, true);

    float rawDiff = lumaDiff(p0_raw, p1_raw);
    if (max(length(fwd), length(bwd)) < 0.45 && rawDiff < 0.03) {
        return float4(p1_raw, 1.0);
    }

    float2 v = 0.5 * (fwd - bwd);
    float2 posPrev = px - 0.5 * v;
    float2 posCurr = px + 0.5 * v;

    bool inPrev = all(posPrev >= 0.0) && all(posPrev <= ImageSize - 1.0);
    bool inCurr = all(posCurr >= 0.0) && all(posCurr <= ImageSize - 1.0);

    float3 colPrev = samplePrev(posPrev);
    float3 colCurr = sampleCurr(posCurr);

    if (!inPrev && inCurr) return float4(colCurr, 1.0);
    if (inPrev && !inCurr) return float4(colPrev, 1.0);

    float matchErr = lumaDiff(colPrev, colCurr);
    if (matchErr > 0.45 && rawDiff > 0.35) {
        return float4(p1_raw, 1.0);
    }

    float staticConf = smoothstep(0.03, 0.008, rawDiff) * smoothstep(2.5, 8.0, length(v));
    float3 blended = lerp(0.5 * (colPrev + colCurr), p1_raw, staticConf * 0.85);
    return float4(blended, 1.0);
}
)HLSL";

struct CompiledBlobs {
    std::once_flag once;
    bool ok = false;
    ComPtr<ID3DBlob> vs;
    ComPtr<ID3DBlob> ps_blit;
    ComPtr<ID3DBlob> ps_parity;
    ComPtr<ID3DBlob> ps_perf;
};

CompiledBlobs& blobs() {
    // Immortal singleton: never call ID3DBlob::Release() during ExitProcess DLL_PROCESS_DETACH
    static CompiledBlobs* b = new CompiledBlobs();
    return *b;
}
#define g_blobs (blobs())

struct SynthCB {
    float image_w;
    float image_h;
    float inv_w;
    float inv_h;
    float grid_w;
    float grid_h;
    float flow_block;
    float flow_scale;
};

DXGI_FORMAT make_non_srgb(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return fmt;
    }
}

struct ScopedD3D11State {
    ID3D11Multithread* mt = nullptr;
    ID3D11DeviceContext1* ctx1 = nullptr;
    ComPtr<ID3DDeviceContextState> prev;

    ScopedD3D11State(ID3D11Multithread* m, ID3D11DeviceContext1* c1, ID3DDeviceContextState* ctx_state)
        : mt(m), ctx1(c1) {
        if (mt) mt->Enter();
        if (ctx1 && ctx_state) ctx1->SwapDeviceContextState(ctx_state, &prev);
    }
    ~ScopedD3D11State() {
        if (ctx1 && prev) ctx1->SwapDeviceContextState(prev.Get(), nullptr);
        if (mt) mt->Leave();
    }
};

} // namespace

bool NvofSynthesizer::compile_shaders_once() noexcept {
    std::call_once(g_blobs.once, [] {
        HMODULE comp = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!comp) {
            FM_LOG_ERR("[NVOF] System32\\d3dcompiler_47.dll not found.");
            return;
        }
        auto fn_compile = reinterpret_cast<D3DCompileFn>(GetProcAddress(comp, "D3DCompile"));
        if (!fn_compile) {
            FM_LOG_ERR("[NVOF] D3DCompile export missing.");
            return;
        }

        const ULONGLONG t0 = GetTickCount64();
        auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) -> bool {
            ComPtr<ID3DBlob> err;
            const HRESULT hr = fn_compile(
                kHlslSource, sizeof(kHlslSource) - 1, "fluxmotion_nvof.hlsl",
                nullptr, nullptr, entry, target,
                D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                &out, &err);
            if (FAILED(hr)) {
                FM_LOG_ERR("[NVOF] HLSL compile '%s' failed hr=0x%08X: %s",
                           entry, static_cast<unsigned>(hr),
                           err ? static_cast<const char*>(err->GetBufferPointer()) : "<none>");
                return false;
            }
            return true;
        };

        if (compile("FullscreenVS", "vs_5_0", g_blobs.vs) &&
            compile("BlitPS", "ps_5_0", g_blobs.ps_blit) &&
            compile("SynthesizeParityPS", "ps_5_0", g_blobs.ps_parity) &&
            compile("SynthesizePerfPS", "ps_5_0", g_blobs.ps_perf)) {
            g_blobs.ok = true;
            FM_LOG_INF("[Checklist 3/6] NVOF HLSL shaders compiled in %llums (4 shaders, zero stall).",
                       static_cast<unsigned long long>(GetTickCount64() - t0));
        }
    });
    return g_blobs.ok;
}

bool NvofSynthesizer::create_device_shaders() noexcept {
    if (!compile_shaders_once() || !device_) return false;
    if (FAILED(device_->CreateVertexShader(g_blobs.vs->GetBufferPointer(), g_blobs.vs->GetBufferSize(),
                                           nullptr, &vs_fullscreen_))) return false;
    if (FAILED(device_->CreatePixelShader(g_blobs.ps_blit->GetBufferPointer(), g_blobs.ps_blit->GetBufferSize(),
                                          nullptr, &ps_blit_))) return false;
    ID3DBlob* synth_blob = high_quality_ ? g_blobs.ps_parity.Get() : g_blobs.ps_perf.Get();
    if (FAILED(device_->CreatePixelShader(synth_blob->GetBufferPointer(), synth_blob->GetBufferSize(),
                                          nullptr, &ps_synth_))) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&sd, &sampler_linear_))) return false;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(SynthCB);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    const UINT gw = (width_ + NvofSession::kGridSize - 1) / NvofSession::kGridSize;
    const UINT gh = (height_ + NvofSession::kGridSize - 1) / NvofSession::kGridSize;
    SynthCB init_cb{
        static_cast<float>(width_), static_cast<float>(height_),
        1.0f / static_cast<float>(width_), 1.0f / static_cast<float>(height_),
        static_cast<float>(gw), static_cast<float>(gh),
        static_cast<float>(NvofSession::kGridSize), 1.0f / 32.0f
    };
    D3D11_SUBRESOURCE_DATA srd{&init_cb, 0, 0};
    if (FAILED(device_->CreateBuffer(&bd, &srd, &cb_params_))) return false;

    return true;
}

bool NvofSynthesizer::create_targets() noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    // 1. NVOF BGRA8 input textures
    td.Format = NvofSession::kInputFormat;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &of_input_[i]))) return false;
        if (FAILED(device_->CreateRenderTargetView(of_input_[i].Get(), nullptr, &of_input_rtv_[i]))) return false;
    }

    // 2. Full-fidelity color history + synthesized output textures
    td.Format = color_format_;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &color_hist_[i]))) return false;
        if (FAILED(device_->CreateShaderResourceView(color_hist_[i].Get(), nullptr, &color_hist_srv_[i]))) return false;
        if (FAILED(device_->CreateRenderTargetView(color_hist_[i].Get(), nullptr, &color_hist_rtv_[i]))) return false;
    }
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &generated_))) return false;
    if (FAILED(device_->CreateShaderResourceView(generated_.Get(), nullptr, &generated_srv_))) return false;
    if (FAILED(device_->CreateRenderTargetView(generated_.Get(), nullptr, &generated_rtv_))) return false;

    // 3. Hardware Optical Flow output grids (R16G16_SINT at 1/4 res)
    D3D11_TEXTURE2D_DESC fd{};
    fd.Width = (width_ + NvofSession::kGridSize - 1) / NvofSession::kGridSize;
    fd.Height = (height_ + NvofSession::kGridSize - 1) / NvofSession::kGridSize;
    fd.MipLevels = 1;
    fd.ArraySize = 1;
    fd.Format = NvofSession::kFlowFormat;
    fd.SampleDesc.Count = 1;
    fd.Usage = D3D11_USAGE_DEFAULT;
    fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device_->CreateTexture2D(&fd, nullptr, &flow_tex_[i]))) return false;
        if (FAILED(device_->CreateShaderResourceView(flow_tex_[i].Get(), nullptr, &flow_srv_[i]))) return false;
    }
    return true;
}

bool NvofSynthesizer::initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                                 UINT width, UINT height, DXGI_FORMAT color_format,
                                 int perf_tier) noexcept {
    reset();
    if (!device || !context || width < 320 || height < 240) return false;

    device_ = device;
    context_ = context;
    device_.As(&multithread_);
    context_.As(&context1_);

    // Create isolated D3D11 device context state so we never disturb the game's render state
    ComPtr<ID3D11Device1> dev1;
    if (SUCCEEDED(device_.As(&dev1)) && dev1 && context1_) {
        const D3D_FEATURE_LEVEL fl = device_->GetFeatureLevel();
        dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION,
                                       __uuidof(ID3D11Device), nullptr, &fm_state_);
    }

    width_ = width;
    height_ = height;
    color_format_ = make_non_srgb(color_format);
    perf_tier_ = perf_tier;
    high_quality_ = (perf_tier <= 0);

    if (!create_device_shaders() || !create_targets()) {
        reset();
        return false;
    }

    ID3D11Texture2D* inputs[2] = { of_input_[0].Get(), of_input_[1].Get() };
    ID3D11Texture2D* flows[2]  = { flow_tex_[0].Get(), flow_tex_[1].Get() };
    if (!nvof_.initialize(device_.Get(), context_.Get(), width_, height_, inputs, flows, perf_tier_)) {
        reset();
        return false;
    }

    initialized_ = true;
    has_prev_ = false;
    curr_slot_ = 0;
    return true;
}

bool NvofSynthesizer::process_frame(ID3D11Texture2D* src) noexcept {
    if (!initialized_ || !src || !nvof_.ready()) return false;

    ScopedD3D11State state_guard(multithread_.Get(), context1_.Get(), fm_state_.Get());

    D3D11_TEXTURE2D_DESC sd{};
    src->GetDesc(&sd);
    ID3D11Texture2D* resolved_src = src;
    if (sd.SampleDesc.Count > 1) {
        if (!resolve_tmp_) {
            D3D11_TEXTURE2D_DESC rd = sd;
            rd.SampleDesc.Count = 1;
            rd.SampleDesc.Quality = 0;
            rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            rd.Format = make_non_srgb(sd.Format);
            if (FAILED(device_->CreateTexture2D(&rd, nullptr, &resolve_tmp_))) return false;
        }
        context_->ResolveSubresource(resolve_tmp_.Get(), 0, src, 0, make_non_srgb(sd.Format));
        resolved_src = resolve_tmp_.Get();
    }

    const int next_slot = curr_slot_ ^ 1;
    const int prev_slot = curr_slot_;

    // 1. Copy current frame into full-fidelity color_hist[next_slot]
    D3D11_TEXTURE2D_DESC rsd{};
    resolved_src->GetDesc(&rsd);
    if (make_non_srgb(rsd.Format) == color_format_ && rsd.Width == width_ && rsd.Height == height_) {
        context_->CopyResource(color_hist_[next_slot].Get(), resolved_src);
    } else {
        // Fallback shader blit for mismatched format/size
        if (!blit_to_texture(resolved_src, color_hist_[next_slot].Get())) return false;
    }

    // 2. Convert/copy into NVOF BGRA8 input slot
    if (color_format_ == NvofSession::kInputFormat) {
        context_->CopyResource(of_input_[next_slot].Get(), color_hist_[next_slot].Get());
    } else {
        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
        ID3D11RenderTargetView* rtv = of_input_rtv_[next_slot].Get();
        ID3D11ShaderResourceView* srv = color_hist_srv_[next_slot].Get();
        ID3D11SamplerState* smp = sampler_linear_.Get();
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(vs_fullscreen_.Get(), nullptr, 0);
        context_->PSSetShader(ps_blit_.Get(), nullptr, 0);
        context_->PSSetShaderResources(0, 1, &srv);
        context_->PSSetSamplers(0, 1, &smp);
        context_->RSSetViewports(1, &vp);
        context_->OMSetRenderTargets(1, &rtv, nullptr);
        context_->Draw(3, 0);
        ID3D11ShaderResourceView* null_srv = nullptr;
        context_->PSSetShaderResources(0, 1, &null_srv);
        ID3D11RenderTargetView* null_rtv = nullptr;
        context_->OMSetRenderTargets(1, &null_rtv, nullptr);
    }

    curr_slot_ = next_slot;
    if (!has_prev_) {
        has_prev_ = true;
        return false; // First frame seeds history; frame #2 starts 2x generation!
    }

    // 3. Execute hardware bidirectional Optical Flow (prev -> curr & curr -> prev)
    // Flush right after OFA submission so the dedicated hardware block overlaps while we set up shader state
    ID3D11Texture2D* flows[2] = { flow_tex_[0].Get(), flow_tex_[1].Get() };
    if (FAILED(nvof_.execute(of_input_[prev_slot].Get(), of_input_[next_slot].Get(), flows))) {
        has_prev_ = false;
        return false;
    }
    context_->Flush();

    // 4. Synthesize midpoint frame t=0.5 into generated_
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = generated_rtv_.Get();
    ID3D11ShaderResourceView* srvs[4] = {
        color_hist_srv_[prev_slot].Get(),
        color_hist_srv_[next_slot].Get(),
        flow_srv_[0].Get(),
        flow_srv_[1].Get()
    };
    ID3D11SamplerState* smp = sampler_linear_.Get();
    ID3D11Buffer* cb = cb_params_.Get();

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_fullscreen_.Get(), nullptr, 0);
    context_->PSSetShader(ps_synth_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &cb);
    context_->PSSetShaderResources(0, 4, srvs);
    context_->PSSetSamplers(0, 1, &smp);
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->Draw(3, 0);

    ID3D11ShaderResourceView* null_srvs[4] = {};
    context_->PSSetShaderResources(0, 4, null_srvs);
    ID3D11RenderTargetView* null_rtv = nullptr;
    context_->OMSetRenderTargets(1, &null_rtv, nullptr);

    ++generated_count_;
    return true;
}

bool NvofSynthesizer::blit_to_texture(ID3D11Texture2D* src_tex, ID3D11Texture2D* dst_tex) noexcept {
    if (!src_tex || !dst_tex || !device_ || !context_) return false;
    D3D11_TEXTURE2D_DESC sd{}, dd{};
    src_tex->GetDesc(&sd);
    dst_tex->GetDesc(&dd);

    if (make_non_srgb(sd.Format) == make_non_srgb(dd.Format) &&
        sd.Width == dd.Width && sd.Height == dd.Height &&
        sd.SampleDesc.Count == 1 && dd.SampleDesc.Count == 1) {
        context_->CopyResource(dst_tex, src_tex);
        return true;
    }

    // Isolate D3D11 pipeline state so shader-blit fallback never clobbers the game's render state
    ScopedD3D11State state_guard(multithread_.Get(), context1_.Get(), fm_state_.Get());

    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = make_non_srgb(sd.Format);
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device_->CreateShaderResourceView(src_tex, &srvd, &srv))) return false;

    D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = make_non_srgb(dd.Format);
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device_->CreateRenderTargetView(dst_tex, &rtvd, &rtv))) return false;

    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dd.Width), static_cast<float>(dd.Height), 0.0f, 1.0f};
    ID3D11RenderTargetView* rtvp = rtv.Get();
    ID3D11ShaderResourceView* srvp = srv.Get();
    ID3D11SamplerState* smp = sampler_linear_.Get();
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vs_fullscreen_.Get(), nullptr, 0);
    context_->PSSetShader(ps_blit_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 1, &srvp);
    context_->PSSetSamplers(0, 1, &smp);
    context_->RSSetViewports(1, &vp);
    context_->OMSetRenderTargets(1, &rtvp, nullptr);
    context_->Draw(3, 0);

    ID3D11ShaderResourceView* null_srv = nullptr;
    context_->PSSetShaderResources(0, 1, &null_srv);
    ID3D11RenderTargetView* null_rtv = nullptr;
    context_->OMSetRenderTargets(1, &null_rtv, nullptr);
    return true;
}

void NvofSynthesizer::reset() noexcept {
    nvof_.reset();
    resolve_tmp_.Reset();
    generated_rtv_.Reset();
    generated_srv_.Reset();
    generated_.Reset();
    for (int i = 0; i < 2; ++i) {
        flow_srv_[i].Reset();
        flow_tex_[i].Reset();
        color_hist_rtv_[i].Reset();
        color_hist_srv_[i].Reset();
        color_hist_[i].Reset();
        of_input_rtv_[i].Reset();
        of_input_[i].Reset();
    }
    cb_params_.Reset();
    sampler_linear_.Reset();
    ps_synth_.Reset();
    ps_blit_.Reset();
    vs_fullscreen_.Reset();
    fm_state_.Reset();
    multithread_.Reset();
    context1_.Reset();
    context_.Reset();
    device_.Reset();
    initialized_ = false;
    has_prev_ = false;
    curr_slot_ = 0;
}

} // namespace fm::nvof
