#pragma once

#include <cstdint>

#include "Hooks/HookFunctions.hpp"
#include "Resources/ResourceTypes.hpp"

namespace Luma {
namespace Resources {
namespace Pool {

struct Stats
{
   bool enabled = false;
   bool active = false;
   uint64_t upload_hits = 0;
   uint64_t upload_misses = 0;
   uint64_t readback_hits = 0;
   uint64_t readback_misses = 0;
   uint64_t default_hits = 0;
   uint64_t default_misses = 0;
   uint64_t texture_hits = 0;
   uint64_t texture_misses = 0;
   uint32_t pooled_buffers = 0;
   uint64_t pooled_bytes = 0;
   uint32_t retiring_buffers = 0;
   uint32_t deferred_queued = 0;
   uint64_t deferred_drained = 0;
   float worst_drain_ms = 0.f;
};

void Register();
void SetOptions(const Options& options);
const Options& GetOptions();
bool IsSupported();
bool IsNeeded();
bool IsActive();
Hooks::D3D11::Functions GetD3D11Functions();
Hooks::D3D12::Functions GetD3D12Functions();
Stats GetStats();
} // namespace Pool
} // namespace Resources
} // namespace Luma
