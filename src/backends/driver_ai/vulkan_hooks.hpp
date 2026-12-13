#pragma once

#include <windows.h>

#include <cstdint>

namespace fm::vulkan_hooks {

using EnsureNvpForVulkanFn = bool (*)(HMODULE* out_nvp_mod, std::uint32_t* out_init_vk_rva);

void initialize(EnsureNvpForVulkanFn ensure_cb, bool enable_present_timing);
void on_module_loaded(HMODULE vk_mod);
bool is_active() noexcept;
void shutdown();

} // namespace fm::vulkan_hooks
