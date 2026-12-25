#pragma once

#include <cstdint>

namespace Luma {
namespace Resources {
namespace Database {

enum class Invalidation : uint8_t
{
   None = 0,
   SwapchainResize = 1 << 0,
   RenderResolutionChange = 1 << 1,
};

constexpr Invalidation operator|(Invalidation a, Invalidation b)
{
   return Invalidation(uint8_t(a) | uint8_t(b));
}

constexpr Invalidation operator&(Invalidation a, Invalidation b)
{
   return Invalidation(uint8_t(a) & uint8_t(b));
}

constexpr bool HasInvalidation(Invalidation value, Invalidation flag)
{
   return (uint8_t(value) & uint8_t(flag)) != 0;
}

} // namespace Database
} // namespace Resources
} // namespace Luma

namespace Luma {
namespace Resources {
namespace Pool {

// Opt-in resource pooling and deferred destruction (fixed in Game::Init).
struct Options
{
   bool enabled = false;
   bool default_active = true;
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
} // namespace Pool
} // namespace Resources
} // namespace Luma
