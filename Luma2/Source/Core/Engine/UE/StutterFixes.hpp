#pragma once

#include <cstdint>
#include <optional>

#include "Engine/UE/EngineVersion.hpp"
#include "Engine/UE/TextureStreaming.hpp"

// Generic UE4 stutter mitigations: combines VRAM-aware texture streaming configuration and occlusion query buffering (prevents
// RHIThread GetQueryData spin-waits and RenderThread stalls).
namespace Luma {
namespace Engine {
namespace UE {
struct StutterFixesConfig
{
   TextureStreamingConfig texture_streaming;
   // r.NumBufferedOcclusionQueries: UE4 supports 1..4 buffered frames before CPU readback stalls on the GPU (0 = untouched)
   int32_t buffered_occlusion_queries = 4;
   // s.ForceGCAfterLevelStreamedOut: avoids a full GC sweep on every minor sub-level unload (periodic GC still runs)
   bool disable_force_gc_after_level_streamed_out = true;
   // Time-slicing caps for AddToWorld / RemoveFromWorld component registration bursts (<= 0 = untouched)
   float level_streaming_actors_update_time_limit_ms = 2.0f;
   float unregister_components_time_limit_ms = 1.0f;
   int32_t level_streaming_registration_granularity = 5;
   int32_t level_streaming_unregistration_granularity = 5;
};

struct StutterFixesResult
{
   Version engine_version;
   TextureStreamingResult texture_streaming;
   std::optional<int32_t> previous_occlusion_queries;
   int32_t applied_occlusion_queries = 0;
};

// Applies generic UE4 stutter mitigations once console variables are initialized (e.g. OnInitSwapchain). Safe from any thread.
StutterFixesResult ApplyStutterFixes(const StutterFixesConfig& config = {});
} // namespace UE
} // namespace Engine
} // namespace Luma
