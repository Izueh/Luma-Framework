#include "Engine/UE/Resolution.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <optional>
#include <string_view>

#include "Engine/UE/ConsoleManager.hpp"
#include "Engine/UE/NativeConsole.hpp"
#include "Log/Log.hpp"
#include "Settings/SettingKeys.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma {
namespace Engine {
namespace UE {
namespace {
constexpr std::array<std::string_view, 3> DYNAMIC_RES_MODE_LABELS = {"Game Default", "Force Off", "Force On"};

// Lock order: never held with another lock
std::mutex state_mutex;
std::optional<int32_t> original_operation_mode;
bool overrode_operation_mode = false;

bool IsDynamicResBoundsVisible()
{
   // Visible in Game Default (0) and Force On (2); hidden in Force Off (1)
   return Settings::Get(Settings::Core::UE_DYNAMIC_RESOLUTION).value != 1;
}

bool IsResolutionSetting(std::string_view key)
{
   return key == Settings::Core::UE_DYNAMIC_RESOLUTION.key || key == Settings::Core::UE_DRS_MIN_SCALE.key ||
      key == Settings::Core::UE_DRS_MAX_SCALE.key;
}

constexpr std::array SETTINGS = {
   Settings::Setting{
      .key = Settings::Core::UE_DYNAMIC_RESOLUTION.key,
      .label = "Dynamic Resolution",
      .tooltip = "Controls Unreal Engine dynamic resolution scaling (r.DynamicRes.OperationMode).\n"
                 "Game Default: keeps the game's own setting and applies improved DRS heuristics when active.\n"
                 "Force Off: disables dynamic resolution (the game keeps control of its own resolution).\n"
                 "Force On: enables dynamic resolution with improved heuristics.",
      .category = "Resolution",
      .default_value = Settings::EnumIndex{0},
      .enum_labels = DYNAMIC_RES_MODE_LABELS,
   },
   Settings::Setting{
      .key = Settings::Core::UE_DRS_MIN_SCALE.key,
      .label = "Min Resolution Scale",
      .tooltip = "Lowest internal resolution percentage dynamic resolution is allowed to drop to (r.DynamicRes.MinScreenPercentage).",
      .category = "Resolution",
      .default_value = 50.f,
      .range = Settings::Range{50.f, 100.f},
      .format = "%.0f%%",
      .is_visible = &IsDynamicResBoundsVisible,
   },
   Settings::Setting{
      .key = Settings::Core::UE_DRS_MAX_SCALE.key,
      .label = "Max Resolution Scale",
      .tooltip = "Highest internal resolution percentage dynamic resolution is allowed to reach (r.DynamicRes.MaxScreenPercentage).",
      .category = "Resolution",
      .default_value = 100.f,
      .range = Settings::Range{50.f, 100.f},
      .format = "%.0f%%",
      .is_visible = &IsDynamicResBoundsVisible,
   },
};

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value&)
{
   if (IsResolutionSetting(setting.key))
      ApplyResolutionControls();
}

float DetectTargetFps()
{
   if (const auto budget_ms = Console::GetFloat(L"r.DynamicRes.FrameTimeBudget"); budget_ms && *budget_ms > 1.f && *budget_ms < 200.f)
      return 1000.f / *budget_ms;
   if (const auto max_fps = Console::GetFloat(L"t.MaxFPS"); max_fps && *max_fps >= 20.f && *max_fps <= 360.f)
      return *max_fps;
   return 60.f;
}
} // namespace

DynamicResTuning ComputeDynamicResTuning(float target_fps)
{
   const float clamped_fps = std::clamp(target_fps, 20.f, 360.f);
   // UE4's default frame-count thresholds (HistorySize=16, MinResolutionChangePeriod=8, MaxConsecutiveOverbudget=2)
   // were authored for 30 FPS (33.3 ms). Scale them with FPS/30 so wall-clock hysteresis stays stable at 60/90/120+ FPS,
   // paired with modern UE5-style headroom (5%), change threshold (3%), and smooth scale-up amortization.
   const float fps_scale = std::max(1.f, clamped_fps / 30.f);

   DynamicResTuning tuning;
   tuning.effective_fps = clamped_fps;
   tuning.gpu_headroom_percent = 5.f;
   tuning.change_percentage_threshold = 3.f;
   tuning.frame_weight_exponent = 0.9f;
   tuning.increase_amortization_blend_factor = 0.9f;
   tuning.history_size = std::clamp(int32_t(std::lround(16.f * fps_scale)), 16, 64);
   tuning.min_resolution_change_period = std::clamp(int32_t(std::lround(8.f * fps_scale)), 8, 32);
   tuning.max_consecutive_overbudget_frames = std::clamp(int32_t(std::lround(2.f * fps_scale)), 2, 8);
   return tuning;
}

void EnableResolutionControls(const ResolutionConfig& config)
{
   EnableNativeConsole();
   if (!Settings::Find(Settings::Core::UE_DYNAMIC_RESOLUTION.key))
   {
      Settings::Register(SETTINGS, Settings::Kind::Luma);
      Settings::AddChangeListener(&OnSettingChanged);
   }
   Settings::SetDefault(Settings::Core::UE_DYNAMIC_RESOLUTION, Settings::EnumIndex{std::clamp(config.default_dynamic_resolution_mode, 0, 2)});
   Settings::SetDefault(Settings::Core::UE_DRS_MIN_SCALE, std::clamp(config.default_min_screen_percentage, 50.f, 100.f));
   Settings::SetDefault(Settings::Core::UE_DRS_MAX_SCALE, std::clamp(config.default_max_screen_percentage, 50.f, 100.f));
}

ResolutionResult ApplyResolutionControls()
{
   ResolutionResult result;
   if (!Settings::Find(Settings::Core::UE_DYNAMIC_RESOLUTION.key))
      return result;

   const int32_t setting_mode = std::clamp(Settings::Get(Settings::Core::UE_DYNAMIC_RESOLUTION).value, 0, 2);
   const float raw_min = std::clamp(Settings::Get(Settings::Core::UE_DRS_MIN_SCALE), 50.f, 100.f);
   const float raw_max = std::clamp(Settings::Get(Settings::Core::UE_DRS_MAX_SCALE), 50.f, 100.f);
   const float min_scale = std::min(raw_min, raw_max);
   const float max_scale = std::max(raw_min, raw_max);

   if (!Console::GetManager())
      return result;

   auto set_int = [&](const wchar_t* name, int32_t value) {
      if (Console::SetInt(name, value))
         result.cvars_updated++;
   };
   auto set_float = [&](const wchar_t* name, float value) {
      if (Console::SetFloat(name, value))
         result.cvars_updated++;
   };

   int32_t effective_op_mode = 0;
   {
      std::scoped_lock lock(state_mutex);
      const std::optional<int32_t> live_op_mode = Console::GetInt(L"r.DynamicRes.OperationMode");
      if (!original_operation_mode && live_op_mode)
         original_operation_mode = *live_op_mode;

      if (setting_mode == 0) // Game Default
      {
         if (overrode_operation_mode && original_operation_mode)
         {
            set_int(L"r.DynamicRes.OperationMode", *original_operation_mode);
            overrode_operation_mode = false;
            effective_op_mode = *original_operation_mode;
         }
         else
         {
            effective_op_mode = live_op_mode.value_or(0);
         }
      }
      else if (setting_mode == 1) // Force Off
      {
         set_int(L"r.DynamicRes.OperationMode", 0);
         overrode_operation_mode = true;
         effective_op_mode = 0;
      }
      else // Force On
      {
         set_int(L"r.DynamicRes.OperationMode", 2);
         overrode_operation_mode = true;
         effective_op_mode = 2;
      }
   }

   result.operation_mode = effective_op_mode;
   result.drs_active = effective_op_mode != 0;

   if (result.drs_active)
   {
      result.tuning = ComputeDynamicResTuning(DetectTargetFps());
      set_float(L"r.DynamicRes.MinScreenPercentage", min_scale);
      set_float(L"r.DynamicRes.MaxScreenPercentage", max_scale);
      set_float(L"r.DynamicRes.TargetedGPUHeadRoomPercentage", result.tuning.gpu_headroom_percent);
      set_int(L"r.DynamicRes.HistorySize", result.tuning.history_size);
      set_int(L"r.DynamicRes.MinResolutionChangePeriod", result.tuning.min_resolution_change_period);
      set_int(L"r.DynamicRes.MaxConsecutiveOverbudgetGPUFrameCount", result.tuning.max_consecutive_overbudget_frames);
      set_float(L"r.DynamicRes.ChangePercentageThreshold", result.tuning.change_percentage_threshold);
      set_float(L"r.DynamicRes.FrameWeightExponent", result.tuning.frame_weight_exponent);
      // UE5 smooth scale-up blend factor (cleanly ignored on UE4 builds where the cvar doesn't exist)
      set_float(L"r.DynamicRes.IncreaseAmortizationBlendFactor", result.tuning.increase_amortization_blend_factor);
   }

   result.applied = result.cvars_updated > 0;
   if (result.applied)
   {
      if (!result.drs_active)
      {
         Log::Info("UE::Resolution: dynamic resolution off (r.DynamicRes.OperationMode=0, {} cvars)", result.cvars_updated);
      }
      else
      {
         Log::Info("UE::Resolution: dynamic resolution active (OperationMode={}, scale={:.0f}-{:.0f}%, ~{:.0f} fps, headroom={:.0f}%, history={}, period={}, overbudget={}, {} cvars)",
            effective_op_mode, min_scale, max_scale, result.tuning.effective_fps, result.tuning.gpu_headroom_percent,
            result.tuning.history_size, result.tuning.min_resolution_change_period, result.tuning.max_consecutive_overbudget_frames, result.cvars_updated);
      }
   }
   return result;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
