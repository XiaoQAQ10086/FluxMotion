#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fm::vtable {

// Lightweight COM vtable slot hook table:
// - Immune to third-party overlays (e.g. RTSSHooks64.dll) that inline-patch dxgi.dll!Present prologues.
// - Supports up to kMaxVtables distinct COM vtables per method slot (e.g. D3D11 vs D3D12 vs wrapper).
// - Lock-free O(1) lookup on hot Present path; atomic CAS restore on shutdown.
class SlotHook {
public:
    static constexpr std::size_t kMaxVtables = 8;

    bool install(void** vtbl, std::size_t slot_index, void* detour) noexcept {
        if (!vtbl || !detour) return false;
        void** slot_addr = &vtbl[slot_index];

        std::lock_guard<std::mutex> lk(mu_);
        // Check if this exact slot was already patched by us
        const std::size_t n = count_.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < n; ++i) {
            if (entries_[i].slot_addr == slot_addr) {
                return true;
            }
        }
        if (n >= kMaxVtables) return false;

        for (int attempt = 0; attempt < 4; ++attempt) {
            void* current = *slot_addr;
            if (!current || current == detour) return false;

            // Publish entry BEFORE patching slot so concurrent callers on other threads
            // immediately see a valid original function pointer on entry to detour.
            entries_[n].vtbl = vtbl;
            entries_[n].slot_addr = slot_addr;
            entries_[n].original = current;
            entries_[n].detour = detour;
            count_.store(n + 1, std::memory_order_release);

            if (patch_pointer_cas(slot_addr, current, detour)) {
                return true;
            }
            // Roll back on CAS race or VirtualProtect failure
            count_.store(n, std::memory_order_release);
            entries_[n] = {};
        }
        return false;
    }

    bool owns_vtable(void** vtbl) const noexcept {
        if (!vtbl) return false;
        const std::size_t n = count_.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < n; ++i) {
            if (entries_[i].vtbl == vtbl) return true;
        }
        return false;
    }

    void* original_raw_for(void** vtbl) const noexcept {
        if (!vtbl) return nullptr;
        const std::size_t n = count_.load(std::memory_order_acquire);
        for (std::size_t i = 0; i < n; ++i) {
            if (entries_[i].vtbl == vtbl) return entries_[i].original;
        }
        return nullptr;
    }

    template <class Fn>
    Fn original_for(void* com_obj) const noexcept {
        const std::size_t n = count_.load(std::memory_order_acquire);
        if (n == 0) return nullptr;
        if (com_obj) {
            void** vtbl = *reinterpret_cast<void***>(com_obj);
            for (std::size_t i = 0; i < n; ++i) {
                if (entries_[i].vtbl == vtbl) {
                    return reinterpret_cast<Fn>(entries_[i].original);
                }
            }
        }
        return reinterpret_cast<Fn>(entries_[0].original);
    }

    void restore_all() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        const std::size_t n = count_.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < n; ++i) {
            if (entries_[i].slot_addr && entries_[i].original && entries_[i].detour) {
                restore_pointer_if_match(entries_[i].slot_addr, entries_[i].detour, entries_[i].original);
            }
        }
        count_.store(0, std::memory_order_release);
    }

    std::size_t count() const noexcept {
        return count_.load(std::memory_order_acquire);
    }

private:
    struct Entry {
        void** vtbl = nullptr;
        void** slot_addr = nullptr;
        void* original = nullptr;
        void* detour = nullptr;
    };

    static bool patch_pointer_cas(void** slot_addr, void* expected, void* replacement) noexcept {
#ifdef _WIN32
        DWORD old_prot = 0;
        if (!VirtualProtect(slot_addr, sizeof(void*), PAGE_READWRITE, &old_prot)) {
            return false;
        }
        void* prev = InterlockedCompareExchangePointer(slot_addr, replacement, expected);
        DWORD ignored = 0;
        VirtualProtect(slot_addr, sizeof(void*), old_prot, &ignored);
        return prev == expected;
#else
        if (*slot_addr != expected) return false;
        *slot_addr = replacement;
        return true;
#endif
    }

    static void restore_pointer_if_match(void** slot_addr, void* expected, void* original) noexcept {
#ifdef _WIN32
        DWORD old_prot = 0;
        if (VirtualProtect(slot_addr, sizeof(void*), PAGE_READWRITE, &old_prot)) {
            InterlockedCompareExchangePointer(slot_addr, original, expected);
            DWORD ignored = 0;
            VirtualProtect(slot_addr, sizeof(void*), old_prot, &ignored);
        }
#else
        if (*slot_addr == expected) *slot_addr = original;
#endif
    }

    std::mutex mu_;
    std::array<Entry, kMaxVtables> entries_{};
    std::atomic_size_t count_{0};
};

} // namespace fm::vtable
