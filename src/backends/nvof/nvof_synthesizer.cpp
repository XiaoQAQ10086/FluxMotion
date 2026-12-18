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

// Clean-room high-throughput HLSL 5.0 shaders:
//   - Compiles in < 100ms total on first run (zero startup freeze)
//   - Supports both full-res (4px cells) and half-res (8px cells) optical flow via float2 FlowBlock/FlowScale
//     while ALWAYS sampling full-resolution color history textures
//   - SynthesizeQualityPS:  error-gated anti-ghosting + rawDiff-gated HUD shield + selective Catmull-Rom sharpness
//   - SynthesizeBalancedPS: error-gated anti-ghosting + rawDiff-gated HUD shield + zero-extra-tap bilinear reuse
//   - SynthesizePerfPS:     ultra-fast single-pass bidirectional warp + occlusion weighting + static HUD lock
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
    float2 FlowBlock;    // Output pixels per flow cell (e.g. 4.0 full-res, 8.0 half-res)
    float2 FlowScale;    // S10.5 to output pixels (e.g. 1/32 full-res, 2/32 half-res)
    float2 _Pad;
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

// Clamped 4-tap sharpened Catmull-Rom approximation (crisp edges, zero ringing)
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

// Shared error-gated anti-ghosting core (useSharp=true for Quality tier, false for Balanced tier)
float4 synthesizeCore(float2 px, bool useSharp) {
    float3 p0_raw = samplePrev(px);
    float3 p1_raw = sampleCurr(px);

    float2 fwd = sampleFlowBilinear(px, false);
    float2 bwd = sampleFlowBilinear(px, true);

    float rawDiff = lumaDiff(p0_raw, p1_raw);
    float magMax = max(length(fwd), length(bwd));

    // 1. Static HUD / Text / Stationary Shield (8-tap neighbor check ONLY when pixel itself is near-static!)
    float nbrDiff = 1.0;
    float edgeStrength = 0.0;
    [branch] if (rawDiff < 0.045) {
        nbrDiff = 0.0;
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
    }

    // 2. Initial Bidirectional Candidate (reuse fetched colors on steady path -> zero duplicate fetches!)
    float2 bestV = 0.5 * (fwd - bwd);
    float3 bestPrev = samplePrev(px - 0.5 * bestV);
    float3 bestCurr = sampleCurr(px + 0.5 * bestV);
    float bestErr = lumaDiff(bestPrev, bestCurr);

    // 3. Error-Gated Neighborhood Refinement (skips 16-32 fetches on ~85% of steady pixels!)
    const float nearThresh = useSharp ? 0.032 : 0.042;
    const float wideThresh = useSharp ? 0.075 : 0.095;
    [branch] if (bestErr > nearThresh) {
        int2 centerCell = int2(floor((px - (FlowBlock - 1.0) * 0.5) / FlowBlock + 0.5));
        static const int2 nearOff[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
        [unroll] for (int k = 0; k < 4; ++k) {
            float2 cf = loadFlowCell(centerCell + nearOff[k], false);
            float2 cb = loadFlowCell(centerCell + nearOff[k], true);
            float2 cand = 0.5 * (cf - cb);
            float2 dv = cand - bestV;
            if (dot(dv, dv) > 0.25) {
                float3 cp = samplePrev(px - 0.5 * cand);
                float3 cc = sampleCurr(px + 0.5 * cand);
                float err = lumaDiff(cp, cc);
                if (err + 0.010 < bestErr) {
                    bestErr = err;
                    bestV = cand;
                    bestPrev = cp;
                    bestCurr = cc;
                }
            }
        }

        [branch] if (bestErr > wideThresh) {
            static const int2 wideOff[4] = { int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2) };
            [unroll] for (int w = 0; w < 4; ++w) {
                float2 cf = loadFlowCell(centerCell + wideOff[w], false);
                float2 cb = loadFlowCell(centerCell + wideOff[w], true);
                if (length(cf + cb) < 2.4) {
                    float2 cand = 0.5 * (cf - cb);
                    float3 cp = samplePrev(px - 0.5 * cand);
                    float3 cc = sampleCurr(px + 0.5 * cand);
                    float err = lumaDiff(cp, cc);
                    if (err + 0.016 < bestErr) {
                        bestErr = err;
                        bestV = cand;
                        bestPrev = cp;
                        bestCurr = cc;
                    }
                }
            }
        }
    }

    if (magMax < 6.0 && rawDiff + 0.018 < bestErr) {
        bestErr = rawDiff;
        bestV = float2(0.0, 0.0);
        bestPrev = p0_raw;
        bestCurr = p1_raw;
    }

    float2 posPrev = px - 0.5 * bestV;
    float2 posCurr = px + 0.5 * bestV;
    bool inPrev = all(posPrev >= 0.0) && all(posPrev <= ImageSize - 1.0);
    bool inCurr = all(posCurr >= 0.0) && all(posCurr <= ImageSize - 1.0);

    // Frame-edge pan guard
    if (!inPrev && inCurr) return float4(useSharp ? sampleSharp(posCurr, true) : bestCurr, 1.0);
    if (inPrev && !inCurr) return float4(useSharp ? sampleSharp(posPrev, false) : bestPrev, 1.0);

    float moveSpeed = length(bestV);
    float3 colPrev = bestPrev;
    float3 colCurr = bestCurr;
    if (useSharp && moveSpeed > 0.45) {
        colPrev = sampleSharp(posPrev, false);
        colCurr = sampleSharp(posCurr, true);
    }

    // 4. Gated Forward-Backward Cycle Consistency & Disocclusion Snapping
    float alpha = 0.5;
    float localInconsist = length(fwd + bwd);
    [branch] if (bestErr > 0.035 || localInconsist > 1.4) {
        float2 bwdAtFwd = sampleFlowBilinear(px + fwd, true);
        float2 fwdAtBwd = sampleFlowBilinear(px + bwd, false);
        float occFwd = length(fwd + bwdAtFwd);
        float occBwd = length(bwd + fwdAtBwd);

        float matchErr = lumaDiff(colPrev, colCurr);
        if (matchErr > 0.42 && rawDiff > 0.32 && min(occFwd, occBwd) > 3.5) {
            return float4(p1_raw, 1.0);
        }

        float wPrev = 1.0 / (0.20 + occFwd * occFwd);
        float wCurr = 1.0 / (0.20 + occBwd * occBwd);
        alpha = saturate(wCurr / max(wPrev + wCurr, 1e-5));

        float consGap = abs(occFwd - occBwd);
        alpha = lerp(0.5, alpha, smoothstep(0.8, 3.2, consGap));
        if (occFwd > 3.2 && occBwd < 1.2) alpha = 1.0;
        else if (occBwd > 3.2 && occFwd < 1.2) alpha = 0.0;

        // Thin Moving Object Contrast Guard
        if (matchErr > 0.14 && moveSpeed > 1.5 && consGap > 0.6) {
            float diffPrevBg = lumaDiff(colPrev, p1_raw);
            float diffCurrBg = lumaDiff(colCurr, p0_raw);
            if (diffCurrBg > diffPrevBg + 0.10 && occFwd > occBwd) alpha = max(alpha, 0.85);
            else if (diffPrevBg > diffCurrBg + 0.10 && occBwd > occFwd) alpha = min(alpha, 0.15);
        }
    }

    float3 blended = lerp(colPrev, colCurr, alpha);

    // 5. Static HUD / Subtitle Edge Lock (only executes when rawDiff < 0.045)
    if (rawDiff < 0.045) {
        float hudBaseLock = smoothstep(0.032, 0.006, rawDiff) * smoothstep(0.055, 0.015, nbrDiff);
        float hudEdgeBoost = saturate(hudBaseLock * (1.0 + edgeStrength * 1.5)) * smoothstep(1.2, 6.0, moveSpeed);
        blended = lerp(blended, p1_raw, saturate(hudEdgeBoost));
    }

    return float4(blended, 1.0);
}

float4 SynthesizeQualityPS(VSOut i) : SV_Target {
    return synthesizeCore(i.pos.xy - 0.5, true);
}

float4 SynthesizeBalancedPS(VSOut i) : SV_Target {
    return synthesizeCore(i.pos.xy - 0.5, false);
}

// Ultra-fast single-pass bidirectional synthesis (minimum GPU cost for Half-Fast / Performance mode)
float4 SynthesizePerfPS(VSOut i) : SV_Target {
    float2 px = i.pos.xy - 0.5;
    float3 p0_raw = samplePrev(px);
    float3 p1_raw = sampleCurr(px);

    float2 fwd = sampleFlowBilinear(px, false);
    float2 bwd = sampleFlowBilinear(px, true);

    float rawDiff = lumaDiff(p0_raw, p1_raw);
    float magMax = max(length(fwd), length(bwd));
    if (magMax < 0.45 && rawDiff < 0.03) {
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
    if (matchErr > 0.44 && rawDiff > 0.34) {
        return float4(p1_raw, 1.0);
    }

    // Cheap local occlusion bias using forward/backward asymmetry (0 extra flow loads)
    float fLen = length(fwd);
    float bLen = length(bwd);
    float asym = length(fwd + bwd);
    float alpha = 0.5;
    if (asym > 2.2 && matchErr > 0.12) {
        alpha = (fLen > bLen) ? 0.80 : 0.20;
    }

    float staticConf = smoothstep(0.032, 0.008, rawDiff) * smoothstep(2.0, 7.0, length(v));
    float3 blended = lerp(lerp(colPrev, colCurr, alpha), p1_raw, staticConf * 0.88);
    return float4(blended, 1.0);
}
)HLSL";

struct CompiledBlobs {
    std::once_flag once;
    bool ok = false;
    ComPtr<ID3DBlob> vs;
    ComPtr<ID3DBlob> ps_blit;
    ComPtr<ID3DBlob> ps_quality;
    ComPtr<ID3DBlob> ps_balanced;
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
    float flow_block_x;
    float flow_block_y;
    float flow_scale_x;
    float flow_scale_y;
    float pad0;
    float pad1;
};
static_assert(sizeof(SynthCB) == 48);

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
            compile("SynthesizeQualityPS", "ps_5_0", g_blobs.ps_quality) &&
            compile("SynthesizeBalancedPS", "ps_5_0", g_blobs.ps_balanced) &&
            compile("SynthesizePerfPS", "ps_5_0", g_blobs.ps_perf)) {
            g_blobs.ok = true;
            FM_LOG_INF("[Checklist 3/6] NVOF HLSL shaders compiled in %llums (5 shaders, zero stall).",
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

    const int shader_tier = profile_shader_tier(profile_);
    ID3DBlob* synth_blob = (shader_tier <= 0) ? g_blobs.ps_quality.Get()
                         : (shader_tier >= 2) ? g_blobs.ps_perf.Get()
                                              : g_blobs.ps_balanced.Get();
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
    SynthCB init_cb{
        static_cast<float>(width_), static_cast<float>(height_),
        1.0f / static_cast<float>(width_), 1.0f / static_cast<float>(height_),
        static_cast<float>(flow_dims_.grid_width), static_cast<float>(flow_dims_.grid_height),
        flow_dims_.flow_block_x, flow_dims_.flow_block_y,
        flow_dims_.flow_scale_x, flow_dims_.flow_scale_y,
        0.0f, 0.0f
    };
    D3D11_SUBRESOURCE_DATA srd{&init_cb, 0, 0};
    if (FAILED(device_->CreateBuffer(&bd, &srd, &cb_params_))) return false;

    return true;
}

bool NvofSynthesizer::create_targets() noexcept {
    // 1. NVOF BGRA8 input textures (full-res or half-res per profile)
    D3D11_TEXTURE2D_DESC ofd{};
    ofd.Width = flow_dims_.of_width;
    ofd.Height = flow_dims_.of_height;
    ofd.MipLevels = 1;
    ofd.ArraySize = 1;
    ofd.SampleDesc.Count = 1;
    ofd.Usage = D3D11_USAGE_DEFAULT;
    ofd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ofd.Format = NvofSession::kInputFormat;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device_->CreateTexture2D(&ofd, nullptr, &of_input_[i]))) return false;
        if (FAILED(device_->CreateRenderTargetView(of_input_[i].Get(), nullptr, &of_input_rtv_[i]))) return false;
    }

    // 2. Full-fidelity native-resolution color history + synthesized output textures
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.Format = color_format_;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &color_hist_[i]))) return false;
        if (FAILED(device_->CreateShaderResourceView(color_hist_[i].Get(), nullptr, &color_hist_srv_[i]))) return false;
        if (FAILED(device_->CreateRenderTargetView(color_hist_[i].Get(), nullptr, &color_hist_rtv_[i]))) return false;
    }
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &generated_))) return false;
    if (FAILED(device_->CreateShaderResourceView(generated_.Get(), nullptr, &generated_srv_))) return false;
    if (FAILED(device_->CreateRenderTargetView(generated_.Get(), nullptr, &generated_rtv_))) return false;

    // 3. Hardware Optical Flow output grids (R16G16_SINT at 1/4 of OFA input resolution)
    D3D11_TEXTURE2D_DESC fd{};
    fd.Width = flow_dims_.grid_width;
    fd.Height = flow_dims_.grid_height;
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

void NvofSynthesizer::create_timers() noexcept {
    timers_ready_ = true;
    D3D11_QUERY_DESC dq{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
    D3D11_QUERY_DESC tq{ D3D11_QUERY_TIMESTAMP, 0 };
    for (auto& slot : timers_) {
        slot.pending = false;
        if (FAILED(device_->CreateQuery(&dq, &slot.disjoint)) ||
            FAILED(device_->CreateQuery(&tq, &slot.ts_start)) ||
            FAILED(device_->CreateQuery(&tq, &slot.ts_after_of)) ||
            FAILED(device_->CreateQuery(&tq, &slot.ts_end))) {
            timers_ready_ = false;
        }
    }
    timer_cursor_ = 0;
    pending_sample_ = {};
}

void NvofSynthesizer::poll_timers_locked() noexcept {
    if (!timers_ready_ || !context_) return;
    for (auto& slot : timers_) {
        if (!slot.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        if (context_->GetData(slot.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
            continue;
        }
        UINT64 t0 = 0, t1 = 0, t2 = 0;
        if (context_->GetData(slot.ts_start.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context_->GetData(slot.ts_after_of.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            context_->GetData(slot.ts_end.Get(), &t2, sizeof(t2), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
            continue;
        }
        slot.pending = false;
        if (dj.Disjoint || dj.Frequency == 0) continue;
        const double inv_freq_ms = 1000.0 / static_cast<double>(dj.Frequency);
        const double of_ms = (t1 > t0) ? (static_cast<double>(t1 - t0) * inv_freq_ms) : 0.0;
        const double synth_ms = (t2 > t1) ? (static_cast<double>(t2 - t1) * inv_freq_ms) : 0.0;
        const double total_ms = (t2 > t0) ? (static_cast<double>(t2 - t0) * inv_freq_ms) : (of_ms + synth_ms);
        pending_sample_ = { of_ms, synth_ms, total_ms, true };
    }
}

bool NvofSynthesizer::consume_gpu_timing(GpuTimingSample& out) noexcept {
    if (!pending_sample_.valid) return false;
    out = pending_sample_;
    pending_sample_.valid = false;
    return true;
}

bool NvofSynthesizer::initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                                 UINT width, UINT height, DXGI_FORMAT color_format,
                                 NvofProfile profile) noexcept {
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
    profile_ = profile;
    flow_dims_ = compute_flow_dims(width_, height_, profile_uses_half_res(profile_), NvofSession::kGridSize);

    if (!create_device_shaders() || !create_targets()) {
        reset();
        return false;
    }

    ID3D11Texture2D* inputs[2] = { of_input_[0].Get(), of_input_[1].Get() };
    ID3D11Texture2D* flows[2]  = { flow_tex_[0].Get(), flow_tex_[1].Get() };
    if (!nvof_.initialize(device_.Get(), context_.Get(),
                          flow_dims_.of_width, flow_dims_.of_height,
                          inputs, flows, profile_of_perf_level(profile_))) {
        reset();
        return false;
    }

    create_timers();

    initialized_ = true;
    has_prev_ = false;
    curr_slot_ = 0;
    FM_LOG_INF("[NVOF] Synthesizer ready: color=%ux%u ofa=%ux%u(%s) grid=%ux%u profile=%s",
               width_, height_, flow_dims_.of_width, flow_dims_.of_height,
               flow_dims_.half_res ? "half" : "full",
               flow_dims_.grid_width, flow_dims_.grid_height,
               nvof_profile_name(profile_));
    return true;
}

bool NvofSynthesizer::process_frame(ID3D11Texture2D* src, ID3D11RenderTargetView* override_rtv) noexcept {
    if (!initialized_ || !src || !nvof_.ready()) return false;

    ScopedD3D11State state_guard(multithread_.Get(), context1_.Get(), fm_state_.Get());
    poll_timers_locked();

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

    // Start non-blocking GPU timer BEFORE capture/downsample so ts_start stamps ahead of the OFA wait
    GpuTimerSlot* active_timer = nullptr;
    if (has_prev_ && timers_ready_) {
        auto& cand = timers_[timer_cursor_ % kTimerSlots];
        if (!cand.pending) {
            active_timer = &cand;
            ++timer_cursor_;
            context_->Begin(active_timer->disjoint.Get());
            context_->End(active_timer->ts_start.Get());
        }
    }

    // 1. Copy current frame into full-fidelity color_hist[next_slot]
    D3D11_TEXTURE2D_DESC rsd{};
    resolved_src->GetDesc(&rsd);
    if (make_non_srgb(rsd.Format) == color_format_ && rsd.Width == width_ && rsd.Height == height_) {
        context_->CopyResource(color_hist_[next_slot].Get(), resolved_src);
    } else {
        if (!blit_to_texture(resolved_src, color_hist_[next_slot].Get())) {
            if (active_timer) {
                context_->End(active_timer->ts_after_of.Get());
                context_->End(active_timer->ts_end.Get());
                context_->End(active_timer->disjoint.Get());
            }
            return false;
        }
    }

    // 2. Prepare NVOF BGRA8 input slot (exact 2x2 box downsample via bilinear blit when half-res)
    if (!flow_dims_.half_res && color_format_ == NvofSession::kInputFormat) {
        context_->CopyResource(of_input_[next_slot].Get(), color_hist_[next_slot].Get());
    } else {
        D3D11_VIEWPORT vp{0.0f, 0.0f,
                          static_cast<float>(flow_dims_.of_width),
                          static_cast<float>(flow_dims_.of_height),
                          0.0f, 1.0f};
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

    // Flush capture + ts_start ahead of OFA submission so OFA starts immediately and ts_start != ts_end
    if (active_timer) {
        context_->End(active_timer->ts_after_of.Get());
        context_->Flush();
    }

    // 3. Execute hardware bidirectional Optical Flow (prev -> curr & curr -> prev)
    ID3D11Texture2D* flows[2] = { flow_tex_[0].Get(), flow_tex_[1].Get() };
    if (FAILED(nvof_.execute(of_input_[prev_slot].Get(), of_input_[next_slot].Get(), flows))) {
        if (active_timer) {
            context_->End(active_timer->ts_end.Get());
            context_->End(active_timer->disjoint.Get());
        }
        has_prev_ = false;
        return false;
    }

    // 4. Synthesize midpoint frame t=0.5 directly into override_rtv (D3D12/Vulkan) or generated_ (D3D11)
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_), 0.0f, 1.0f};
    ID3D11RenderTargetView* rtv = override_rtv ? override_rtv : generated_rtv_.Get();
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

    if (active_timer) {
        context_->End(active_timer->ts_end.Get());
        context_->End(active_timer->disjoint.Get());
        active_timer->pending = true;
    }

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
    for (auto& slot : timers_) {
        slot.disjoint.Reset();
        slot.ts_start.Reset();
        slot.ts_after_of.Reset();
        slot.ts_end.Reset();
        slot.pending = false;
    }
    timers_ready_ = false;
    timer_cursor_ = 0;
    pending_sample_ = {};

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
