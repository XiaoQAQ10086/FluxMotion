#include "backends/nvof/nvof_session.hpp"

#include <wrl/client.h>

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <vector>

#include "common/jsonl_logger.hpp"

namespace fm::nvof::sdk5 {
#include "nvOpticalFlowD3D11.h"
inline constexpr unsigned kApiVersion = NV_OF_API_VERSION;
static_assert(kApiVersion == 0x50 && sizeof(void*) == 8);
static_assert(sizeof(NV_OF_D3D11_API_FUNCTION_LIST) == 80);
static_assert(sizeof(NV_OF_INIT_PARAMS) == 64);
static_assert(sizeof(NV_OF_EXECUTE_INPUT_PARAMS) == 56);
static_assert(sizeof(NV_OF_EXECUTE_OUTPUT_PARAMS) == 48);
} // namespace fm::nvof::sdk5
#undef NV_OF_API_VERSION
#undef NV_OF_API_MAJOR_VERSION
#undef NV_OF_API_MINOR_VERSION

namespace fm::nvof {
namespace {

using namespace sdk5;
using Microsoft::WRL::ComPtr;

struct NvofRuntime {
    HMODULE mod = nullptr;
    NV_OF_D3D11_API_FUNCTION_LIST api{};
    bool loaded = false;
};

NvofRuntime g_nvof_rt;
std::once_flag g_nvof_once;

void ensure_nvof_runtime_loaded() {
    std::call_once(g_nvof_once, [] {
        g_nvof_rt.mod = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!g_nvof_rt.mod) {
            FM_LOG_ERR("[NVOF] System32\\nvofapi64.dll not found (requires NVIDIA Turing+ driver).");
            return;
        }
        auto fn_create = reinterpret_cast<decltype(&NvOFAPICreateInstanceD3D11)>(
            GetProcAddress(g_nvof_rt.mod, "NvOFAPICreateInstanceD3D11"));
        auto fn_ver = reinterpret_cast<decltype(&NvOFGetMaxSupportedApiVersion)>(
            GetProcAddress(g_nvof_rt.mod, "NvOFGetMaxSupportedApiVersion"));
        std::uint32_t max_ver = 0;
        if (!fn_create || !fn_ver || fn_ver(&max_ver) != NV_OF_SUCCESS || max_ver < kApiVersion) {
            FM_LOG_ERR("[NVOF] D3D11 Optical Flow API 5.0 unsupported (max_ver=0x%X).", max_ver);
            return;
        }
        const NV_OF_STATUS st = fn_create(kApiVersion, &g_nvof_rt.api);
        if (st != NV_OF_SUCCESS) {
            FM_LOG_ERR("[NVOF] NvOFAPICreateInstanceD3D11(API5) failed: NV_OF=%d.", int(st));
            return;
        }
        const auto& a = g_nvof_rt.api;
        g_nvof_rt.loaded = a.nvCreateOpticalFlowD3D11 && a.nvOFInit && a.nvOFGetCaps &&
                           a.nvOFExecute && a.nvOFDestroy &&
                           a.nvOFGetSurfaceFormatCountD3D11 && a.nvOFGetSurfaceFormatD3D11 &&
                           a.nvOFRegisterResourceD3D11 && a.nvOFUnregisterResourceD3D11;
        if (g_nvof_rt.loaded) {
            FM_LOG_INF("[Checklist 3/6] nvofapi64.dll D3D11 API 5.0 loaded (max_ver=0x%X).", max_ver);
        }
    });
}

} // namespace

struct NvofSession::Impl {
    NvOFHandle session = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Query> done_query;

    struct RegTex {
        ComPtr<ID3D11Texture2D> tex;
        NvOFGPUBufferHandle handle = nullptr;
    } reg[4];

    bool initialized = false;
    bool submitted = false;
    bool faulted = false;
    bool temporal_hints = true;
    int active_perf_tier = 1;
    ID3D11Texture2D* last_curr = nullptr;
    ULONGLONG last_exec_ms = 0;

    bool check_status(NV_OF_STATUS st, const char* op) {
        if (st == NV_OF_SUCCESS) return true;
        char detail[256]{};
        std::uint32_t sz = sizeof(detail);
        if (session && g_nvof_rt.api.nvOFGetLastError) {
            g_nvof_rt.api.nvOFGetLastError(session, detail, &sz);
            detail[sizeof(detail) - 1] = '\0';
        }
        FM_LOG_ERR("[NVOF] %s failed: NV_OF=%d (%s)", op, int(st), detail);
        return false;
    }

    bool query_caps(NV_OF_CAPS cap, std::vector<std::uint32_t>& out) {
        std::uint32_t cnt = 0;
        if (!check_status(g_nvof_rt.api.nvOFGetCaps(session, cap, nullptr, &cnt), "nvOFGetCaps(count)")) return false;
        if (cnt == 0 || cnt > 64) return false;
        out.resize(cnt);
        if (!check_status(g_nvof_rt.api.nvOFGetCaps(session, cap, out.data(), &cnt), "nvOFGetCaps(values)")) return false;
        out.resize(cnt);
        return !out.empty();
    }

    bool init(ID3D11Device* dev, ID3D11DeviceContext* ctx, UINT width, UINT height,
              ID3D11Texture2D* const frames[2], ID3D11Texture2D* const flows[2], int perf_tier) {
        if (!dev || !ctx || !frames || !flows) return false;
        device = dev;
        context = ctx;

        if (!check_status(g_nvof_rt.api.nvCreateOpticalFlowD3D11(dev, ctx, &session), "nvCreateOpticalFlowD3D11")) {
            return false;
        }

        // Validate resolution & grid=4 capability
        std::vector<std::uint32_t> vals;
        if (!query_caps(NV_OF_CAPS_WIDTH_MIN, vals) || width < vals[0]) return false;
        if (!query_caps(NV_OF_CAPS_WIDTH_MAX, vals) || width > vals[0]) return false;
        if (!query_caps(NV_OF_CAPS_HEIGHT_MIN, vals) || height < vals[0]) return false;
        if (!query_caps(NV_OF_CAPS_HEIGHT_MAX, vals) || height > vals[0]) return false;
        if (!query_caps(NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, vals) ||
            std::find(vals.begin(), vals.end(), kGridSize) == vals.end()) {
            FM_LOG_ERR("[NVOF] Output grid size %u not supported by GPU.", kGridSize);
            return false;
        }

        NV_OF_INIT_PARAMS p{};
        p.width = width;
        p.height = height;
        p.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
        p.mode = NV_OF_MODE_OPTICALFLOW;
        p.perfLevel = (perf_tier <= 0) ? NV_OF_PERF_LEVEL_SLOW
                    : (perf_tier >= 2) ? NV_OF_PERF_LEVEL_FAST
                                       : NV_OF_PERF_LEVEL_MEDIUM;
        p.predDirection = NV_OF_PRED_DIRECTION_BOTH;
        p.inputBufferFormat = NV_OF_BUFFER_FORMAT_ABGR8; // D3D11 maps ABGR8 -> DXGI_FORMAT_B8G8R8A8_UNORM

        NV_OF_STATUS st = g_nvof_rt.api.nvOFInit(session, &p);
        if (st != NV_OF_SUCCESS && p.perfLevel != NV_OF_PERF_LEVEL_MEDIUM) {
            FM_LOG_INF("[NVOF] Preset %d rejected (%d); falling back to MEDIUM preset.", int(p.perfLevel), int(st));
            p.perfLevel = NV_OF_PERF_LEVEL_MEDIUM;
            st = g_nvof_rt.api.nvOFInit(session, &p);
        }
        if (!check_status(st, "nvOFInit")) return false;

        for (int i = 0; i < 4; ++i) {
            ID3D11Texture2D* tex = (i < 2) ? frames[i] : flows[i - 2];
            if (!tex) return false;
            reg[i].tex = tex;
            if (!check_status(g_nvof_rt.api.nvOFRegisterResourceD3D11(session, tex, &reg[i].handle),
                              "nvOFRegisterResourceD3D11")) {
                return false;
            }
        }

        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_EVENT;
        if (FAILED(dev->CreateQuery(&qd, &done_query))) return false;

        initialized = true;
        active_perf_tier = (p.perfLevel == NV_OF_PERF_LEVEL_SLOW) ? 0
                         : (p.perfLevel == NV_OF_PERF_LEVEL_FAST) ? 2 : 1;
        const char* preset_str = (p.perfLevel == NV_OF_PERF_LEVEL_SLOW) ? "SLOW"
                               : (p.perfLevel == NV_OF_PERF_LEVEL_FAST) ? "FAST"
                                                                        : "MEDIUM";
        FM_LOG_INF("[Checklist 4/6] NVOF D3D11 API5 session ACTIVE: %ux%u grid=%u preset=%s pred=BOTH",
                   width, height, kGridSize, preset_str);
        return true;
    }

    NvOFGPUBufferHandle find_handle(ID3D11Texture2D* tex, int begin, int end) const noexcept {
        for (int i = begin; i < end; ++i) {
            if (reg[i].tex.Get() == tex) return reg[i].handle;
        }
        return nullptr;
    }

    HRESULT execute(ID3D11Texture2D* prev, ID3D11Texture2D* curr, ID3D11Texture2D* const flows[2]) {
        if (!initialized || faulted) return DXGI_ERROR_DEVICE_RESET;
        if (!prev || !curr || prev == curr || !flows || !flows[0] || !flows[1]) return E_INVALIDARG;

        NV_OF_EXECUTE_INPUT_PARAMS in{};
        in.inputFrame = find_handle(prev, 0, 2);
        in.referenceFrame = find_handle(curr, 0, 2);
        const ULONGLONG now = GetTickCount64();
        const bool consecutive = temporal_hints && (prev == last_curr) && (now - last_exec_ms < 250);
        in.disableTemporalHints = consecutive ? NV_OF_FALSE : NV_OF_TRUE;

        NV_OF_EXECUTE_OUTPUT_PARAMS out{};
        out.outputBuffer = find_handle(flows[0], 2, 4);
        out.bwdOutputBuffer = find_handle(flows[1], 2, 4);
        if (!in.inputFrame || !in.referenceFrame || !out.outputBuffer || !out.bwdOutputBuffer) {
            return E_INVALIDARG;
        }

        submitted = true;
        NV_OF_STATUS st = g_nvof_rt.api.nvOFExecute(session, &in, &out);
        if (consecutive && (st == NV_OF_ERR_INVALID_PARAM || st == NV_OF_ERR_UNSUPPORTED_FEATURE)) {
            temporal_hints = false;
            in.disableTemporalHints = NV_OF_TRUE;
            st = g_nvof_rt.api.nvOFExecute(session, &in, &out);
        }
        if (!check_status(st, "nvOFExecute")) {
            faulted = true;
            return E_FAIL;
        }
        last_curr = curr;
        last_exec_ms = now;
        const HRESULT hr = device->GetDeviceRemovedReason();
        if (FAILED(hr)) faulted = true;
        return hr;
    }

    bool quiesce() noexcept {
        if (faulted) return false;
        if (!submitted || !context || !done_query) return true;
        context->End(done_query.Get());
        context->Flush();
        const ULONGLONG t0 = GetTickCount64();
        while (GetTickCount64() - t0 < 400) {
            BOOL ok = FALSE;
            const HRESULT hr = context->GetData(done_query.Get(), &ok, sizeof(ok), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr == S_OK && ok) {
                submitted = false;
                return true;
            }
            if (FAILED(hr)) break;
            Sleep(0);
        }
        faulted = true;
        return false;
    }

    ~Impl() {
        for (auto& r : reg) {
            if (r.handle && g_nvof_rt.api.nvOFUnregisterResourceD3D11) {
                g_nvof_rt.api.nvOFUnregisterResourceD3D11(r.handle);
                r.handle = nullptr;
            }
        }
        if (session && g_nvof_rt.api.nvOFDestroy) {
            g_nvof_rt.api.nvOFDestroy(session);
            session = nullptr;
        }
    }
};

NvofSession::NvofSession() = default;
NvofSession::~NvofSession() { reset(); }

bool NvofSession::runtime_available() noexcept {
    ensure_nvof_runtime_loaded();
    return g_nvof_rt.loaded;
}

bool NvofSession::initialize(ID3D11Device* device, ID3D11DeviceContext* context,
                             UINT width, UINT height,
                             ID3D11Texture2D* const input_frames[2],
                             ID3D11Texture2D* const flow_outputs[2],
                             int perf_tier) noexcept {
    reset();
    if (!runtime_available()) return false;
    auto cand = std::make_unique<Impl>();
    if (!cand->init(device, context, width, height, input_frames, flow_outputs, perf_tier)) {
        return false;
    }
    impl_ = std::move(cand);
    return true;
}

HRESULT NvofSession::execute(ID3D11Texture2D* prev_frame, ID3D11Texture2D* curr_frame,
                             ID3D11Texture2D* const flow_outputs[2]) noexcept {
    if (!impl_) return E_UNEXPECTED;
    return impl_->execute(prev_frame, curr_frame, flow_outputs);
}

int NvofSession::actual_perf_tier() const noexcept {
    return impl_ ? impl_->active_perf_tier : 1;
}

bool NvofSession::ready() const noexcept {
    return impl_ && impl_->initialized && !impl_->faulted;
}

void NvofSession::reset() noexcept {
    if (!impl_) return;
    if (!impl_->quiesce()) {
        // Keep faulted NVOF session alive to avoid driver crash during teardown
        (void)impl_.release();
    } else {
        impl_.reset();
    }
}

} // namespace fm::nvof
