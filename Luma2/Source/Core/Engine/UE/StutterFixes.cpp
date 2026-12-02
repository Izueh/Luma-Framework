#include "Engine/UE/StutterFixes.hpp"

#include <algorithm>

#include "Engine/UE/ConsoleManager.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Engine {
namespace UE {
StutterFixesResult ApplyStutterFixes(const StutterFixesConfig& config)
{
   StutterFixesResult result;
   result.engine_version = GetVersion();
   result.texture_streaming = ApplyTextureStreaming(config.texture_streaming);

   if (Console::GetManager())
   {
      if (config.buffered_occlusion_queries > 0)
      {
         const int32_t target = std::clamp(config.buffered_occlusion_queries, 1, 4);
         result.previous_occlusion_queries = Console::GetInt(L"r.NumBufferedOcclusionQueries");
         const int32_t current = result.previous_occlusion_queries.value_or(0);
         const int32_t effective = std::max(target, current);
         if (Console::SetInt(L"r.NumBufferedOcclusionQueries", effective))
         {
            result.applied_occlusion_queries = effective;
            Log::Info("UE::StutterFixes: r.NumBufferedOcclusionQueries {} -> {}", current, effective);
         }
      }

      auto apply_int = [](const wchar_t* name, const char* narrow_name, int32_t target) {
         if (const auto prev = Console::GetInt(name); prev && Console::SetInt(name, target))
            Log::Info("UE::StutterFixes: {} {} -> {}", narrow_name, *prev, target);
      };
      auto apply_float = [](const wchar_t* name, const char* narrow_name, float target) {
         if (const auto prev = Console::GetFloat(name); prev && Console::SetFloat(name, target))
            Log::Info("UE::StutterFixes: {} {:.2f} -> {:.2f}", narrow_name, *prev, target);
      };

      if (config.disable_force_gc_after_level_streamed_out)
         apply_int(L"s.ForceGCAfterLevelStreamedOut", "s.ForceGCAfterLevelStreamedOut", 0);
      if (config.level_streaming_actors_update_time_limit_ms > 0.f)
         apply_float(L"s.LevelStreamingActorsUpdateTimeLimit", "s.LevelStreamingActorsUpdateTimeLimit", config.level_streaming_actors_update_time_limit_ms);
      if (config.unregister_components_time_limit_ms > 0.f)
         apply_float(L"s.UnregisterComponentsTimeLimit", "s.UnregisterComponentsTimeLimit", config.unregister_components_time_limit_ms);
      if (config.level_streaming_registration_granularity > 0)
         apply_int(L"s.LevelStreamingComponentsRegistrationGranularity", "s.LevelStreamingComponentsRegistrationGranularity", config.level_streaming_registration_granularity);
      if (config.level_streaming_unregistration_granularity > 0)
         apply_int(L"s.LevelStreamingComponentsUnregistrationGranularity", "s.LevelStreamingComponentsUnregistrationGranularity", config.level_streaming_unregistration_granularity);
   }
   return result;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
