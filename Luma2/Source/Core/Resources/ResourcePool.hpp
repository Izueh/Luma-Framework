#pragma once

#include <cstdint>

#include "Hooks/HookFunctions.hpp"

namespace Luma {
namespace Resources {
namespace Pool {
// Opt-in resource pooling and deferred destruction (fixed in Game::Init).
struct Options
{
   bool enabled = false;
   bool pool_upload_buffers = true;
   bool pool_readback_buffers = true;
   bool pool_default_buffers = false;
   bool pool_streaming_textures = false;
   bool throttle_releases = true;
   bool persistent_map = true;
   // 0 = no hard cap; governed by idle_evict_frames and DXGI/system memory pressure instead.
   uint32_t max_upload_pool_mb = 0;
   uint32_t max_readback_pool_mb = 0;
   uint32_t max_default_pool_mb = 0;
   uint32_t max_texture_pool_mb = 0;
   uint32_t idle_evict_frames = 1800;
   float release_budget_ms = 1.5f;
};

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
