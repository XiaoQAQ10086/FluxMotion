#pragma once

#include <cstdint>
#include <string>

#include "common/abi.hpp"
#include "common/config.hpp"
#include "core/gpu_probe.hpp"

namespace fm::driver_ai {

bool initialize(const fm::config::Config& cfg, const fm::gpu::ProbeResult& gpu);
void shutdown();
void fill_status(fm::abi::RuntimeStatus& status);

} // namespace fm::driver_ai
