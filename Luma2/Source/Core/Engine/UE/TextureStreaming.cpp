#include "Engine/UE/TextureStreaming.hpp"

#include <algorithm>
#include <cmath>

#include "Engine/UE/ConsoleManager.hpp"
#include "Log/Log.hpp"
#include "System/DXGI/DXGIMemory.hpp"

namespace Luma {
namespace Engine {
namespace UE {
int32_t ComputeRecommendedPoolMb(uint64_t vram_budget_mb, int32_t current_pool_mb, int32_t max_pool_mb)
{
   if (vram_budget_mb == 0)
      return current_pool_mb;

   double target = 0.0;
   if (vram_budget_mb <= 4096)
      target = double(vram_budget_mb) * 0.50;
   else if (vram_budget_mb <= 8192)
      target = double(vram_budget_mb) * 0.55;
   else
   {
      // Leave at least 3.5 GB (or 35% of budget) for render targets, DLSS/FG, OS, and non-streaming textures
      const double by_fraction = double(vram_budget_mb) * 0.65;
      const double by_reserve = double(vram_budget_mb) - 3584.0;
      target = std::min(by_fraction, by_reserve);
   }

   // Round to 64 MB increments for clean pool sizing
   int32_t computed = int32_t(std::floor(target / 64.0) * 64.0);
   computed = std::clamp(computed, 1024, std::max(1024, max_pool_mb));
   // Never shrink a pool the game or user's Engine.ini already configured larger
   return std::max(computed, current_pool_mb);
}

TextureStreamingResult ApplyTextureStreaming(const TextureStreamingConfig& config)
{
   TextureStreamingResult result;
   if (!Console::GetManager())
      return result;

   result.previous_pool_mb = Console::GetInt(L"r.Streaming.PoolSize");
   const int32_t current_pool = result.previous_pool_mb.value_or(0);

   int32_t target_pool = config.pool_size_mb;
   if (target_pool <= 0)
   {
      if (const auto mem = System::DXGI::QueryVideoMemory(config.adapter_luid))
      {
         result.vram_budget_mb = mem->budget_mb;
         target_pool = ComputeRecommendedPoolMb(mem->budget_mb, current_pool, config.max_auto_pool_size_mb);
      }
   }

   if (target_pool > 0)
   {
      if (Console::SetInt(L"r.Streaming.UseFixedPoolSize", 0))
         result.cvars_updated++;
      if (Console::SetInt(L"r.Streaming.LimitPoolSizeToVRAM", 0))
         result.cvars_updated++;
      if (Console::SetInt(L"r.Streaming.PoolSize", target_pool))
      {
         result.applied_pool_mb = target_pool;
         result.cvars_updated++;
      }
   }

   if (config.tune_hidden_primitive_scale)
   {
      const int32_t effective_pool = target_pool > 0 ? target_pool : current_pool;
      const float scale = effective_pool >= 6144 ? config.hidden_primitive_scale_high_vram : config.hidden_primitive_scale_low_vram;
      if (Console::SetFloat(L"r.Streaming.HiddenPrimitiveScale", scale))
         result.cvars_updated++;
   }

   if (config.amortize_uploads && config.max_textures_per_frame > 0)
   {
      if (Console::SetInt(L"r.Streaming.AmortizeCPUToGPUCopy", 1))
         result.cvars_updated++;
      if (Console::SetInt(L"r.Streaming.MaxNumTexturesToStreamPerFrame", config.max_textures_per_frame))
         result.cvars_updated++;
   }

   if (config.static_components_per_frame > 0)
   {
      if (Console::SetInt(L"r.Streaming.NumStaticComponentsProcessedPerFrame", config.static_components_per_frame))
         result.cvars_updated++;
   }

   if (config.async_loading_time_limit_ms > 0.f)
   {
      if (Console::SetFloat(L"s.AsyncLoadingTimeLimit", config.async_loading_time_limit_ms))
         result.cvars_updated++;
   }

   result.applied = result.cvars_updated > 0;
   if (result.applied)
   {
      Log::Info("UE::TextureStreaming: applied {} cvars (VRAM budget {} MB, PoolSize {} -> {} MB, Amortize={}, MaxPerFrame={}, StaticComp={})",
         result.cvars_updated, result.vram_budget_mb, current_pool, result.applied_pool_mb, config.amortize_uploads ? 1 : 0,
         config.max_textures_per_frame, config.static_components_per_frame);
   }
   return result;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
