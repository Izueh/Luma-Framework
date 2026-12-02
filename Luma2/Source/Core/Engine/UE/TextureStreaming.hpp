#pragma once

#include <cstdint>
#include <optional>

// Generic UE4 texture streaming configuration via Engine::UE::Console: sizes r.Streaming.PoolSize dynamically from local GPU VRAM,
// keeps occluded textures resident when VRAM allows, and enables per-frame upload amortization to prevent traversal hitches.
namespace Luma {
namespace Engine {
namespace UE {
struct TextureStreamingConfig
{
   // Adapter LUID to query VRAM from (0 = highest-VRAM hardware adapter)
   uint64_t adapter_luid = 0;
   // Explicit pool size override in MB (0 = compute automatically from GPU VRAM budget)
   int32_t pool_size_mb = 0;
   // Upper bound when computing pool size automatically
   int32_t max_auto_pool_size_mb = 10240;
   // Enable r.Streaming.AmortizeCPUToGPUCopy + r.Streaming.MaxNumTexturesToStreamPerFrame
   bool amortize_uploads = true;
   int32_t max_textures_per_frame = 4;
   // r.Streaming.NumStaticComponentsProcessedPerFrame (0 = leave game default untouched)
   int32_t static_components_per_frame = 10;
   // r.Streaming.HiddenPrimitiveScale: keeps briefly occluded textures from dropping mips when pool has headroom
   bool tune_hidden_primitive_scale = true;
   float hidden_primitive_scale_high_vram = 1.0f; // Pool >= 6144 MB
   float hidden_primitive_scale_low_vram = 0.75f; // Pool < 6144 MB
   // s.AsyncLoadingTimeLimit in ms (0 = leave game default untouched)
   float async_loading_time_limit_ms = 0.f;
};

struct TextureStreamingResult
{
   bool applied = false;
   uint64_t vram_budget_mb = 0;
   std::optional<int32_t> previous_pool_mb;
   int32_t applied_pool_mb = 0;
   uint32_t cvars_updated = 0;
};

// Pure helper: computes a safe streaming pool size in MB from local VRAM budget without lowering an already-larger user/game pool.
int32_t ComputeRecommendedPoolMb(uint64_t vram_budget_mb, int32_t current_pool_mb, int32_t max_pool_mb = 10240);

// Applies the UE4 texture streaming improvements once the engine has initialized its console variables (e.g. OnInitSwapchain).
// Safe to call from any thread; idempotent.
TextureStreamingResult ApplyTextureStreaming(const TextureStreamingConfig& config = {});
} // namespace UE
} // namespace Engine
} // namespace Luma
