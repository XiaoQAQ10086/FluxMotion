#pragma once

#include <windows.h>

#include <cstdint>

namespace fm::nvof_vk {

void initialize(bool enable_present_timing);
void on_module_loaded(HMODULE mod);
bool is_active() noexcept;
std::uint64_t generated_frames() noexcept;
void shutdown();

} // namespace fm::nvof_vk
