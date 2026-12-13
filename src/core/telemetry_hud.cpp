#include "core/telemetry_hud.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "common/jsonl_logger.hpp"

namespace fm::telemetry {
namespace {

constexpr std::size_t kRingSize = 256;
constexpr std::size_t kRingMask = kRingSize - 1;

struct Sample {
    std::atomic_uint64_t qpc{0};
    std::atomic_uint32_t present_us{0};
};

struct Runtime {
    fm::config::Config cfg;
    char backend_tag[32] = "DriverAI";
    char api_tag[16] = "Init";

    std::atomic_bool running{false};
    std::atomic_bool hud_visible{true};
    std::atomic_bool any_gfx_activity{false};
    std::atomic_bool native_wrapped{false};
    std::atomic<HWND> game_hwnd{nullptr};

    std::atomic_uint64_t write_seq{0};
    std::array<Sample, kRingSize> ring{};

    LARGE_INTEGER qpc_freq{};
    HANDLE thread = nullptr;

    std::mutex stats_mu;
    FrameStats last_stats{};
};

Runtime g_rt;

void update_api_tag(const char* tag) noexcept {
    if (!tag || !*tag) return;
    // Benign single-writer or idempotent ASCII tag update
    strncpy_s(g_rt.api_tag, sizeof(g_rt.api_tag), tag, _TRUNCATE);
}

FrameStats compute_window_stats(double window_seconds, bool sm_active) {
    FrameStats out{};
    const std::uint64_t seq = g_rt.write_seq.load(std::memory_order_acquire);
    out.total_frames = seq;
    if (seq < 2 || g_rt.qpc_freq.QuadPart <= 0) return out;

    const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(seq, kRingSize));
    std::vector<std::pair<std::uint64_t, std::uint32_t>> samples;
    samples.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t idx = static_cast<std::size_t>((seq - count + i) & kRingMask);
        const std::uint64_t t = g_rt.ring[idx].qpc.load(std::memory_order_relaxed);
        const std::uint32_t p = g_rt.ring[idx].present_us.load(std::memory_order_relaxed);
        if (t > 0) samples.emplace_back(t, p);
    }
    if (samples.size() < 2) return out;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double freq = static_cast<double>(g_rt.qpc_freq.QuadPart);
    const std::uint64_t cutoff = (now.QuadPart > static_cast<LONGLONG>(window_seconds * freq))
                                     ? static_cast<std::uint64_t>(now.QuadPart - static_cast<LONGLONG>(window_seconds * freq))
                                     : 0;

    std::vector<double> dt_ms;
    dt_ms.reserve(samples.size());
    double present_sum_ms = 0.0;
    std::size_t present_n = 0;

    for (std::size_t i = 1; i < samples.size(); ++i) {
        if (samples[i].first < cutoff) continue;
        if (samples[i].first <= samples[i - 1].first) continue;
        const double ms = static_cast<double>(samples[i].first - samples[i - 1].first) * 1000.0 / freq;
        if (ms > 0.1 && ms < 1000.0) {
            dt_ms.push_back(ms);
            present_sum_ms += static_cast<double>(samples[i].second) / 1000.0;
            ++present_n;
        }
    }
    if (dt_ms.empty()) return out;

    double sum_ms = 0.0;
    for (double v : dt_ms) sum_ms += v;
    out.avg_frame_ms = sum_ms / static_cast<double>(dt_ms.size());
    if (out.avg_frame_ms > 0.01) {
        out.game_fps = 1000.0 / out.avg_frame_ms;
    }
    out.out_fps = sm_active ? (out.game_fps * 2.0) : out.game_fps;
    if (present_n > 0) {
        out.avg_present_ms = present_sum_ms / static_cast<double>(present_n);
    }

    std::sort(dt_ms.begin(), dt_ms.end());
    const std::size_t p95_idx = std::min(dt_ms.size() - 1, static_cast<std::size_t>(dt_ms.size() * 0.95));
    const std::size_t p99_idx = std::min(dt_ms.size() - 1, static_cast<std::size_t>(dt_ms.size() * 0.99));
    out.p95_frame_ms = dt_ms[p95_idx];
    if (dt_ms[p99_idx] > 0.01) {
        out.low1_fps = 1000.0 / dt_ms[p99_idx];
    }
    return out;
}

// ============================================================================
// Pure-GDI Zero-GPU-Overhead Layered Overlay Window
// ============================================================================
constexpr int kHudWidth = 500;
constexpr int kHudHeight = 56;

struct HudWindow {
    HWND hwnd = nullptr;
    HDC mem_dc = nullptr;
    HBITMAP dib = nullptr;
    HBITMAP old_bmp = nullptr;
    std::uint32_t* pixels = nullptr;
    HFONT font_bold = nullptr;
    HFONT font_reg = nullptr;
    bool shown = false;

    static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(h, msg, wp, lp);
    }

    bool create() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &wnd_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"FluxMotionHudClass_v1";
        RegisterClassExW(&wc);

        hwnd = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            wc.lpszClassName,
            L"FluxMotion HUD",
            WS_POPUP,
            g_rt.cfg.hud_pos_x, g_rt.cfg.hud_pos_y,
            kHudWidth, kHudHeight,
            nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return false;

        HDC screen_dc = GetDC(nullptr);
        mem_dc = CreateCompatibleDC(screen_dc);
        ReleaseDC(nullptr, screen_dc);
        if (!mem_dc) {
            destroy();
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kHudWidth;
        bmi.bmiHeader.biHeight = -kHudHeight; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib || !bits) {
            destroy();
            return false;
        }
        pixels = static_cast<std::uint32_t*>(bits);
        old_bmp = static_cast<HBITMAP>(SelectObject(mem_dc, dib));

        font_bold = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        font_reg = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_MODERN, L"Consolas");
        return true;
    }

    void destroy() {
        if (font_bold) { DeleteObject(font_bold); font_bold = nullptr; }
        if (font_reg)  { DeleteObject(font_reg);  font_reg = nullptr; }
        if (mem_dc && old_bmp) { SelectObject(mem_dc, old_bmp); old_bmp = nullptr; }
        if (dib)    { DeleteObject(dib); dib = nullptr; }
        if (mem_dc) { DeleteDC(mem_dc);  mem_dc = nullptr; }
        if (hwnd)   { DestroyWindow(hwnd); hwnd = nullptr; }
        pixels = nullptr;
        shown = false;
    }

    void hide() {
        if (hwnd && shown) {
            ShowWindow(hwnd, SW_HIDE);
            shown = false;
        }
    }

    static std::uint32_t premul(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) noexcept {
        const std::uint32_t pr = (std::uint32_t(r) * a) / 255u;
        const std::uint32_t pg = (std::uint32_t(g) * a) / 255u;
        const std::uint32_t pb = (std::uint32_t(b) * a) / 255u;
        return (std::uint32_t(a) << 24) | (pr << 16) | (pg << 8) | pb;
    }

    void render(HWND target_game_hwnd, const wchar_t* line1, const wchar_t* line2,
                std::uint8_t accent_r, std::uint8_t accent_g, std::uint8_t accent_b) {
        if (!hwnd || !mem_dc || !pixels) return;

        // Clear to dark translucent background (premultiplied BGRA)
        const std::uint8_t bg_a = static_cast<std::uint8_t>(std::clamp(g_rt.cfg.hud_opacity, 64, 255));
        const std::uint32_t bg_px = premul(14, 18, 26, bg_a);
        const std::uint32_t border_px = premul(55, 68, 92, bg_a);
        const std::uint32_t accent_px = premul(accent_r, accent_g, accent_b, 255);

        for (int y = 0; y < kHudHeight; ++y) {
            std::uint32_t* row = pixels + y * kHudWidth;
            for (int x = 0; x < kHudWidth; ++x) {
                if (x < 4) {
                    row[x] = accent_px;
                } else if (y == 0 || y == kHudHeight - 1 || x == kHudWidth - 1) {
                    row[x] = border_px;
                } else {
                    row[x] = bg_px;
                }
            }
        }

        // Draw crisp text via GDI, then fix alpha channel on written glyphs (GDI clears alpha to 0)
        SetBkMode(mem_dc, TRANSPARENT);
        HGDIOBJ prev_font = SelectObject(mem_dc, font_bold);
        SetTextColor(mem_dc, RGB(240, 246, 255));
        RECT r1{14, 6, kHudWidth - 10, 28};
        DrawTextW(mem_dc, line1, -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        SelectObject(mem_dc, font_reg);
        SetTextColor(mem_dc, RGB(196, 214, 232));
        RECT r2{14, 29, kHudWidth - 10, 50};
        DrawTextW(mem_dc, line2, -1, &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(mem_dc, prev_font);

        // Restore full alpha on any pixel touched by GDI text drawing
        for (int i = 0; i < kHudWidth * kHudHeight; ++i) {
            if ((pixels[i] & 0xFF000000u) == 0 && (pixels[i] & 0x00FFFFFFu) != 0) {
                pixels[i] |= 0xFF000000u;
            }
        }

        POINT pt_dst{g_rt.cfg.hud_pos_x, g_rt.cfg.hud_pos_y};
        if (target_game_hwnd && IsWindow(target_game_hwnd)) {
            POINT client_origin{0, 0};
            if (ClientToScreen(target_game_hwnd, &client_origin)) {
                pt_dst.x = client_origin.x + g_rt.cfg.hud_pos_x;
                pt_dst.y = client_origin.y + g_rt.cfg.hud_pos_y;
            }
        }

        POINT pt_src{0, 0};
        SIZE sz{kHudWidth, kHudHeight};
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;

        if (!shown) {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            shown = true;
        }
        SetWindowPos(hwnd, HWND_TOPMOST, pt_dst.x, pt_dst.y, kHudWidth, kHudHeight,
                     SWP_NOACTIVATE | SWP_NOSIZE);
        UpdateLayeredWindow(hwnd, nullptr, &pt_dst, &sz, mem_dc, &pt_src, 0, &bf, ULW_ALPHA);
    }
};

HWND find_active_game_hwnd() noexcept {
    HWND fg = GetForegroundWindow();
    if (fg) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId() && !IsIconic(fg)) {
            return fg;
        }
    }
    HWND recorded = g_rt.game_hwnd.load(std::memory_order_acquire);
    if (recorded && IsWindow(recorded) && IsWindowVisible(recorded) && !IsIconic(recorded)) {
        // Only show when our game window is foreground so we never float over other apps
        if (fg == recorded) return recorded;
    }
    return nullptr;
}

DWORD WINAPI telemetry_thread_proc(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    HudWindow hud;
    const bool allow_hud_window = g_rt.cfg.hud_enabled;
    if (allow_hud_window) {
        hud.create();
    }

    bool prev_key_down = false;
    ULONGLONG last_stats_log_ms = GetTickCount64();

    while (g_rt.running.load(std::memory_order_acquire)) {
        // Pump any messages for our layered window so Windows never flags it unresponsive
        if (hud.hwnd) {
            MSG msg{};
            while (PeekMessageW(&msg, hud.hwnd, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        HWND fg_game_hwnd = find_active_game_hwnd();

        // Hotkey toggle (rising-edge detection, zero global keyboard hook)
        if (g_rt.cfg.hud_toggle_vk != 0) {
            const bool down = (GetAsyncKeyState(static_cast<int>(g_rt.cfg.hud_toggle_vk)) & 0x8000) != 0;
            if (down && !prev_key_down && (fg_game_hwnd || g_rt.any_gfx_activity.load())) {
                const bool now_vis = !g_rt.hud_visible.load();
                g_rt.hud_visible.store(now_vis);
                FM_LOG_INF("[Overlay] HUD toggled %s via hotkey (VK=0x%X).", now_vis ? "ON" : "OFF", g_rt.cfg.hud_toggle_vk);
            }
            prev_key_down = down;
        }

        const auto shm = query_nvidia_overlay_shm();
        const bool sm_active = (shm.shm_available && shm.pid_matches && shm.sm_active && shm.err_mask == 0) ||
                               g_rt.native_wrapped.load(std::memory_order_relaxed);

        const FrameStats st = compute_window_stats(1.2, sm_active);
        {
            std::lock_guard<std::mutex> lk(g_rt.stats_mu);
            g_rt.last_stats = st;
        }

        // Render or hide HUD
        if (hud.hwnd) {
            HWND target = g_rt.hud_visible.load() ? fg_game_hwnd : nullptr;
            if (target && g_rt.any_gfx_activity.load()) {
                const char* api_str = (shm.shm_available && shm.pid_matches && shm.api_code != 0)
                                          ? shm.api_name()
                                          : g_rt.api_tag;
                const char* sm_label = "STANDBY";
                std::uint8_t ar = 243, ag = 156, ab = 18; // amber
                if (shm.shm_available && shm.pid_matches && shm.err_mask != 0) {
                    sm_label = "ERR";
                    ar = 231; ag = 76; ab = 60; // red
                } else if (sm_active) {
                    sm_label = "ACTIVE (2x)";
                    ar = 46; ag = 204; ab = 113; // green
                }

                wchar_t line1[160]{};
                wchar_t line2[160]{};
                swprintf_s(line1, L"FluxMotion [%hs]   SM: %hs (%hs)",
                           g_rt.backend_tag, sm_label, api_str);

                if (st.game_fps > 0.5) {
                    swprintf_s(line2, L"Game %5.1f -> Out ~%5.1f FPS | %4.1fms (P95 %4.1f) | Pres %4.2fms",
                               st.game_fps, st.out_fps, st.avg_frame_ms, st.p95_frame_ms, st.avg_present_ms);
                } else {
                    swprintf_s(line2, L"Waiting for frames... (F10: Toggle HUD)");
                }
                hud.render(target, line1, line2, ar, ag, ab);
            } else {
                hud.hide();
            }
        }

        // Periodic stats logging
        if (g_rt.cfg.periodic_stats_seconds > 0) {
            const ULONGLONG now_ms = GetTickCount64();
            if (now_ms - last_stats_log_ms >= static_cast<ULONGLONG>(g_rt.cfg.periodic_stats_seconds) * 1000ULL) {
                last_stats_log_ms = now_ms;
                if (st.total_frames > 0 && st.game_fps > 0.5) {
                    FM_LOG_INF("[Stats] api=%s smActive=%u(shm=%u,err=0x%X) | Game=%.1f FPS -> Out~%.1f FPS | FrameAvg=%.2fms P95=%.2fms 1%%Low=%.1f FPS | PresentCall=%.3fms (frames=%llu)",
                               (shm.shm_available && shm.pid_matches && shm.api_code != 0) ? shm.api_name() : g_rt.api_tag,
                               sm_active ? 1u : 0u,
                               (shm.shm_available && shm.pid_matches && shm.sm_active) ? 1u : 0u,
                               shm.err_mask,
                               st.game_fps, st.out_fps,
                               st.avg_frame_ms, st.p95_frame_ms, st.low1_fps,
                               st.avg_present_ms,
                               static_cast<unsigned long long>(st.total_frames));
                }
            }
        }

        Sleep(250);
    }

    hud.destroy();
    return 0;
}

} // namespace

OverlayShmSnapshot query_nvidia_overlay_shm() noexcept {
    OverlayShmSnapshot snap{};
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, "Global\\{52813408-3561-4705-820a-2b3b78be92ba}");
    if (!h) return snap;
    const void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0x1000);
    if (view) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(view) + 0xCB4;
        snap.shm_available = true;
        std::memcpy(&snap.flags, p + 0, 4);
        snap.err_mask = p[5];
        snap.sm_active = (p[7] != 0);
        std::memcpy(&snap.api_code, p + 8, 4);
        std::memcpy(&snap.reported_pid, p + 12, 4);
        snap.pid_matches = (snap.reported_pid == GetCurrentProcessId());
        UnmapViewOfFile(view);
    }
    CloseHandle(h);
    return snap;
}

void start(const fm::config::Config& cfg, const char* backend_tag) {
    if (g_rt.running.exchange(true)) return;
    g_rt.cfg = cfg;
    g_rt.hud_visible.store(cfg.hud_enabled);
    if (backend_tag && *backend_tag) {
        strncpy_s(g_rt.backend_tag, sizeof(g_rt.backend_tag), backend_tag, _TRUNCATE);
    }
    QueryPerformanceFrequency(&g_rt.qpc_freq);

    // Only spawn the lightweight background thread if HUD or periodic stats are requested
    if (cfg.hud_enabled || cfg.periodic_stats_seconds > 0) {
        g_rt.thread = CreateThread(nullptr, 0, &telemetry_thread_proc, nullptr, 0, nullptr);
    }
}

void stop() {
    if (!g_rt.running.exchange(false)) return;
    if (g_rt.thread) {
        WaitForSingleObject(g_rt.thread, 1000);
        CloseHandle(g_rt.thread);
        g_rt.thread = nullptr;
    }
}

void record_present_sample(double present_call_ms, const char* api_tag, HWND game_hwnd) noexcept {
    g_rt.any_gfx_activity.store(true, std::memory_order_relaxed);
    if (game_hwnd) {
        g_rt.game_hwnd.store(game_hwnd, std::memory_order_release);
    }
    if (api_tag) update_api_tag(api_tag);

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const std::uint64_t seq = g_rt.write_seq.fetch_add(1, std::memory_order_acq_rel);
    const std::size_t idx = static_cast<std::size_t>(seq & kRingMask);
    const auto us = static_cast<std::uint32_t>(std::clamp(present_call_ms * 1000.0, 0.0, 1000000.0));
    g_rt.ring[idx].qpc.store(static_cast<std::uint64_t>(now.QuadPart), std::memory_order_relaxed);
    g_rt.ring[idx].present_us.store(us, std::memory_order_relaxed);
}

void notify_api_activity(const char* api_tag, HWND game_hwnd, bool native_wrapped) noexcept {
    g_rt.any_gfx_activity.store(true, std::memory_order_relaxed);
    if (game_hwnd) {
        g_rt.game_hwnd.store(game_hwnd, std::memory_order_release);
    }
    if (native_wrapped) {
        g_rt.native_wrapped.store(true, std::memory_order_release);
    }
    if (api_tag) update_api_tag(api_tag);
}

bool has_any_graphics_activity() noexcept {
    return g_rt.any_gfx_activity.load(std::memory_order_acquire);
}

FrameStats latest_stats() noexcept {
    std::lock_guard<std::mutex> lk(g_rt.stats_mu);
    return g_rt.last_stats;
}

} // namespace fm::telemetry
