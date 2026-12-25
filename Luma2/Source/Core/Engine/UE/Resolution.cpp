#include "Engine/UE/Resolution.hpp"
#include "Engine/UE/ResolutionKeys.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "Engine/UE/ConsoleManager.hpp"
#include "Log/Log.hpp"
#include "System/MonitorDisplay.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma {
namespace Engine {
namespace UE {
namespace {
// Constants
constexpr std::string_view RESOLUTION_TABLE[] = {"Luma", "Engine", "Unreal", "Resolution"};
constexpr std::string_view ADVANCED_TABLE[] = {"Luma", "Engine", "Unreal", "Advanced"};
constexpr Settings::Id<bool> FORCE_TAA{"Luma.Engine.Unreal.Advanced.ForceTAA"};
constexpr Settings::Id<bool> SCALE_SHADOWS{"Luma.Engine.Unreal.Advanced.ScaleShadowsWithAspectRatio"};
constexpr std::array<std::string_view, 3> DYNAMIC_RES_MODE_LABELS = {"Game Default", "Force Off", "Force On"};
// Widest range the FPS limit can be saved with; narrowed to the display's refresh rate once known
constexpr float MAX_FPS_LIMIT = 1000.f;

// State
std::mutex status_mutex;
std::string g_resolution_status = "Not run";
std::string g_tweaks_status = "Idle";
bool g_warned_no_console = false;
bool g_warned_no_drs_cvar = false;

// Lock order: state_mutex before Console's mutex / tracked_mutex.
std::mutex state_mutex;
std::optional<int32_t> original_operation_mode;
bool overrode_operation_mode = false;
// The game's dynamic resolution bounds and frame time budget, restored in Game Default and once Max FPS is back to 0
std::optional<float> original_drs_min;
std::optional<float> original_drs_max;
bool overrode_drs_bounds = false;
std::optional<int32_t> original_taa_samples;
std::optional<int32_t> drs_samples, sr_samples, applied_samples;
std::optional<float> original_frame_time_budget;
bool overrode_frame_time_budget = false;
// t.MaxFPS before Luma first wrote it, restored when the setting goes back to 0
std::optional<float> original_max_fps;
bool max_fps_range_set = false;
std::string last_summary;

// Helpers
bool IsDynamicResBoundsVisible()
{
   // Force On (2) only: Game Default keeps the game's own scales, Force Off has none
   return Settings::Get(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION) == 2;
}

bool IsResolutionSetting(std::string_view key)
{
   return key == Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION.key || key == Engine::UE::Resolution::Keys::UE_DRS_MIN_SCALE.key ||
      key == Engine::UE::Resolution::Keys::UE_DRS_MAX_SCALE.key || key == Engine::UE::Resolution::Keys::UE_MAX_FPS.key;
}

// Under state_mutex. Only capture the baseline when the first override begins.
bool UpdateSamples()
{
   const auto desired = sr_samples ? sr_samples : drs_samples;
   if (desired == applied_samples)
      return false;
   if (!original_taa_samples)
      original_taa_samples = Console::Get<int32_t>(L"r.TemporalAASamples");
   if (!original_taa_samples)
      return false;
   // Restore the individual GT/RT values, including when the two originally differed.
   if (desired)
   {
      if (!Console::Set(L"r.TemporalAASamples", *desired))
         return false;
   }
   else if (!Console::Restore(L"r.TemporalAASamples") && !Console::Set(L"r.TemporalAASamples", *original_taa_samples))
      return false;
   applied_samples = desired;
   if (!desired)
      original_taa_samples.reset();
   return true;
}

const std::array SETTINGS = {
   Settings::WithSchema(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION, {RESOLUTION_TABLE, "DynamicResolution"}, 0, Settings::Setting{
                                                                                                                            .label = "Dynamic Resolution",
                                                                                                                            .tooltip = "Controls Unreal Engine dynamic resolution scaling (r.DynamicRes.OperationMode).\n"
                                                                                                                                       "Game Default: keeps the game's own setting and resolution scales, with improved DRS heuristics when active.\n"
                                                                                                                                       "Force Off: disables dynamic resolution (the game keeps control of its own resolution).\n"
                                                                                                                                       "Force On: enables dynamic resolution with improved heuristics.",
                                                                                                                            .section = Settings::Section::UnrealEngine,
                                                                                                                            .category = "Unreal Engine - Resolution",
                                                                                                                            .enum_labels = DYNAMIC_RES_MODE_LABELS,
                                                                                                                         }),
   Settings::WithSchema(Engine::UE::Resolution::Keys::UE_DRS_MIN_SCALE, {RESOLUTION_TABLE, "MinScale"}, 50.f, Settings::Setting{
                                                                                                                 .label = "Minimum Resolution Scale",
                                                                                                                 .tooltip = "Lowest internal resolution percentage dynamic resolution is allowed to drop to (r.DynamicRes.MinScreenPercentage).",
                                                                                                                 .section = Settings::Section::UnrealEngine,
                                                                                                                 .category = "Unreal Engine - Resolution",
                                                                                                                 .range = Settings::Range{50.f, 100.f},
                                                                                                                 .format = "%.0f%%",
                                                                                                                 .live = true,
                                                                                                                 .is_visible = &IsDynamicResBoundsVisible,
                                                                                                              }),
   Settings::WithSchema(Engine::UE::Resolution::Keys::UE_DRS_MAX_SCALE, {RESOLUTION_TABLE, "MaxScale"}, 100.f, Settings::Setting{
                                                                                                                  .label = "Maximum Resolution Scale",
                                                                                                                  .tooltip = "Highest internal resolution percentage dynamic resolution is allowed to reach (r.DynamicRes.MaxScreenPercentage).",
                                                                                                                  .section = Settings::Section::UnrealEngine,
                                                                                                                  .category = "Unreal Engine - Resolution",
                                                                                                                  .range = Settings::Range{50.f, 100.f},
                                                                                                                  .format = "%.0f%%",
                                                                                                                  .live = true,
                                                                                                                  .is_visible = &IsDynamicResBoundsVisible,
                                                                                                               }),
   Settings::WithSchema(Engine::UE::Resolution::Keys::UE_MAX_FPS, {RESOLUTION_TABLE, "MaxFps"}, 0.f, Settings::Setting{
                                                                                                        .label = "Frame Rate Limit",
                                                                                                        .tooltip = "Frame rate limit (t.MaxFPS), up to the display's refresh rate. 0 leaves it to the game's own frame rate option.",
                                                                                                        .section = Settings::Section::UnrealEngine,
                                                                                                        .category = "Unreal Engine - Resolution",
                                                                                                        .range = Settings::Range{0.f, MAX_FPS_LIMIT},
                                                                                                        .format = "%.0f fps",
                                                                                                        .live = true,
                                                                                                     }),
   Settings::WithSchema(Engine::UE::Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100, {RESOLUTION_TABLE, "ForceScreenPercentage100"}, false, Settings::Setting{
                                                                                                                                                .label = "Force 100% Screen Percentage",
                                                                                                                                                .tooltip = "Forces r.ScreenPercentage and r.SecondaryScreenPercentage.GameViewport to 100%.",
                                                                                                                                                .section = Settings::Section::UnrealEngine,
                                                                                                                                                .category = "Unreal Engine - Resolution",
                                                                                                                                             }),
};

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value&)
{
   if (!IsResolutionSetting(setting.key))
      return;
   // Min above max moves max up, max below min moves min down: the nested change applies them both
   const float min_scale = Settings::Get(Engine::UE::Resolution::Keys::UE_DRS_MIN_SCALE);
   const float max_scale = Settings::Get(Engine::UE::Resolution::Keys::UE_DRS_MAX_SCALE);
   if (min_scale > max_scale)
   {
      if (setting.key == Engine::UE::Resolution::Keys::UE_DRS_MIN_SCALE.key)
         Settings::Set(Engine::UE::Resolution::Keys::UE_DRS_MAX_SCALE, min_scale);
      else
         Settings::Set(Engine::UE::Resolution::Keys::UE_DRS_MIN_SCALE, max_scale);
      return;
   }
   ApplyResolutionControls();
}

// The game's window when it's in front (MonitorFromWindow picks the primary display otherwise)
HWND FindGameWindow()
{
   HWND window = GetForegroundWindow();
   DWORD process_id = 0;
   return window && GetWindowThreadProcessId(window, &process_id) && process_id == GetCurrentProcessId() ? window : nullptr;
}

// t.MaxFPS: 0 leaves it to the game (its own frame rate option writes it), above that Luma's limit. The display's refresh rate
// bounds the slider once known.
uint32_t ApplyMaxFps()
{
   if (!max_fps_range_set)
   {
      max_fps_range_set = true;
      const uint32_t refresh_hz = System::Display::GetMaxRefreshRate(FindGameWindow());
      if (refresh_hz > 0)
         Settings::SetRange(Engine::UE::Resolution::Keys::UE_MAX_FPS.key, Settings::Range{0.f, float(refresh_hz)});
   }
   const float wanted = std::max(Settings::Get(Engine::UE::Resolution::Keys::UE_MAX_FPS), 0.f);
   std::scoped_lock lock(state_mutex);
   if (wanted <= 0.f)
   {
      if (!original_max_fps)
         return 0;
      const float original = *original_max_fps;
      original_max_fps.reset();
      return Console::Set(L"t.MaxFPS", original) ? 1u : 0u;
   }
   const std::optional<float> live = Console::Get<float>(L"t.MaxFPS");
   if (!live)
      return 0;
   if (!original_max_fps)
      original_max_fps = *live;
   if (*live == wanted)
      return 0;
   return Console::Set(L"t.MaxFPS", wanted) ? 1u : 0u;
}

// Luma's Max FPS, else the game's frame time budget (as it was before Luma wrote it), else its t.MaxFPS
float DetectTargetFps()
{
   if (const float max_fps = Settings::Get(Engine::UE::Resolution::Keys::UE_MAX_FPS); max_fps > 0.f)
      return max_fps;
   std::optional<float> budget_ms;
   {
      std::scoped_lock lock(state_mutex);
      budget_ms = original_frame_time_budget ? original_frame_time_budget : Console::Get<float>(L"r.DynamicRes.FrameTimeBudget");
   }
   if (budget_ms && *budget_ms > 1.f && *budget_ms < 200.f)
      return 1000.f / *budget_ms;
   if (const auto max_fps = Console::Get<float>(L"t.MaxFPS"); max_fps && *max_fps >= 20.f && *max_fps <= 360.f)
      return *max_fps;
   return 60.f;
}
} // namespace

void SyncTemporalAASamples(uint2 render_size, uint2 output_size, bool sr_active)
{
   std::scoped_lock lock(state_mutex);
   if (sr_active)
   {
      if (!render_size.y || !output_size.y)
         return;
      const float ratio = float(output_size.y) / float(render_size.y);
      sr_samples = 1 << int(std::lround(std::log2(std::clamp(8.f * ratio * ratio, 8.f, 64.f))));
   }
   else
      sr_samples.reset();
   UpdateSamples();
}

DynamicResTuning ComputeDynamicResTuning(float target_fps)
{
   const float clamped_fps = std::clamp(target_fps, 20.f, 360.f);
   // Default frame-count thresholds (HistorySize=16, MinResolutionChangePeriod=8, MaxConsecutiveOverbudget=2)
   // were authored for 30 FPS (33.3 ms). Scale them with FPS/30 so wall-clock hysteresis stays stable at 60/90/120+ FPS,
   // paired with 5% headroom, 3% change threshold, and smooth scale-up amortization.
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

void RegisterConsoleTweaks()
{
   static const std::array tweaks = {
      Settings::WithSchema(FORCE_TAA, {ADVANCED_TABLE, "ForceTAA"}, false, Settings::Setting{
                                                                              .label = "Force temporal anti-aliasing",
                                                                              .section = Settings::Section::UnrealEngine,
                                                                              .category = "Unreal Engine - Advanced",
                                                                           }),
      Settings::WithSchema(SCALE_SHADOWS, {ADVANCED_TABLE, "ScaleShadowsWithAspectRatio"}, false, Settings::Setting{
                                                                                                     .label = "Scale shadow resolution for wider displays",
                                                                                                     .section = Settings::Section::UnrealEngine,
                                                                                                     .category = "Unreal Engine - Advanced",
                                                                                                  }),
   };
   Settings::Register(tweaks, Settings::Kind::Luma);
}

void UpdateConsoleTweaks(ConsoleTweaks& state, uint32_t version, uint2 output, bool sr_active, bool enabled)
{
   if (version < 400) return;
   const bool force = enabled && Settings::Get(FORCE_TAA);
   // Automatically force 100% screen percentage for UE 4.3-4.27 when neither AA nor SR is active.
   const bool check_scale = enabled && !sr_active && !force && version >= 403 && version <= 427;
   const auto method = version >= 500 ? L"r.AntiAliasingMethod" : L"r.DefaultFeature.AntiAliasing";
   constexpr auto quality = L"r.PostProcessAAQuality";
   auto apply = [](bool& owned, const wchar_t* name, bool wanted, Console::Value value) {
      if (wanted)
      {
         const bool was_owned = owned;
         owned = Console::Set(name, value) || owned;
         if (!was_owned && owned)
            Log::Info("UE::ConsoleTweaks: overriding {}", name == std::wstring_view(L"r.ScreenPercentage") ? "r.ScreenPercentage" : (name == std::wstring_view(L"r.SecondaryScreenPercentage.GameViewport") ? "r.SecondaryScreenPercentage.GameViewport" : (name == std::wstring_view(L"r.AntiAliasingMethod") ? "r.AntiAliasingMethod" : (name == std::wstring_view(L"r.DefaultFeature.AntiAliasing") ? "r.DefaultFeature.AntiAliasing" : "r.PostProcessAAQuality"))));
      }
      else if (owned && Console::Restore(name))
      {
         owned = false;
         Log::Info("UE::ConsoleTweaks: restored {}", name == std::wstring_view(L"r.ScreenPercentage") ? "r.ScreenPercentage" : (name == std::wstring_view(L"r.SecondaryScreenPercentage.GameViewport") ? "r.SecondaryScreenPercentage.GameViewport" : (name == std::wstring_view(L"r.AntiAliasingMethod") ? "r.AntiAliasingMethod" : (name == std::wstring_view(L"r.DefaultFeature.AntiAliasing") ? "r.DefaultFeature.AntiAliasing" : "r.PostProcessAAQuality"))));
      }
   };
   int32_t aa = -1;
   int32_t level = -1;
   if (force || check_scale || state.method || state.quality)
   {
      aa = Console::Get<int32_t>(method).value_or(-1);
      level = version < 500 ? Console::Get<int32_t>(quality).value_or(-1) : -1;
      apply(state.method, method, force && aa >= 0 && (aa <= 1 || (state.method && aa == 2)), 2);
      apply(state.quality, quality, force && level >= 0 && (level < 3 || (state.quality && level == 4)), 4);
   }
   const bool force_screen_100 = enabled && Settings::Find(Engine::UE::Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100.key) &&
      Settings::Get(Engine::UE::Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100) &&
      Settings::Get(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION) != 2;
   const bool native = force_screen_100 || (check_scale && (aa == 0 || (version < 500 && level == 0)));
   apply(state.primary, L"r.ScreenPercentage", native, 100.f);
   apply(state.secondary, L"r.SecondaryScreenPercentage.GameViewport", enabled && version >= 419 && version <= 427, 100.f);

   constexpr auto shadow = L"r.Shadow.MaxCSMResolution";
   constexpr double reference = 16.0 / 9.0;
   const double aspect = output.y ? double(output.x) / output.y : 0;
   if (enabled && Settings::Get(SCALE_SHADOWS) && aspect > reference)
   {
      auto current = Console::Get<int32_t>(shadow);
      if (current && *current > 0 && *current <= 16384)
      {
         if (*current != state.shadow_target) state.shadow_base = *current;
         const double scale = std::sqrt((aspect * aspect + 1) / (reference * reference + 1));
         const auto target = int32_t(std::lround(std::min(16384.0, state.shadow_base * scale)));
         if (Console::Set(shadow, target))
         {
            if (state.shadow_target != target)
               Log::Info("UE::ConsoleTweaks: r.Shadow.MaxCSMResolution {} -> {}", state.shadow_base, target);
            state.shadow_target = target;
         }
      }
   }
   else if (state.shadow_target && Console::Restore(shadow))
   {
      Log::Info("UE::ConsoleTweaks: restored r.Shadow.MaxCSMResolution");
      state.shadow_target = 0;
   }

   const std::string summary = std::format("taa={}, screen100={}, shadow={}",
      state.method || state.quality ? "forced" : "auto",
      state.primary || state.secondary ? "100%" : "auto",
      state.shadow_target ? std::to_string(state.shadow_target) : "auto");
   std::scoped_lock lock(status_mutex);
   g_tweaks_status = summary;
}

void EnableResolutionControls(const ResolutionConfig& config)
{
   if (!Settings::Find(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION.key))
   {
      Settings::Register(SETTINGS, Settings::Kind::Luma);
      static const Settings::Compatibility::Rule rules[] = {{
         .id = "ue.ForceScreenPercentage100",
         .setting = Engine::UE::Resolution::Keys::UE_FORCE_SCREEN_PERCENTAGE_100.key,
         .check = []() -> std::optional<std::string> {
            return Settings::Get(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION) == 2 ? std::optional<std::string>("Dynamic Resolution is active") : std::nullopt;
         },
      }};
      Settings::Compatibility::Register(rules);
      Settings::AddChangeListener(&OnSettingChanged);
   }
   Settings::SetDefault(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION, std::clamp(config.default_dynamic_resolution_mode, 0, 2));
   Settings::SetDefault(Engine::UE::Resolution::Keys::UE_DRS_MIN_SCALE, std::clamp(config.default_min_screen_percentage, 50.f, 100.f));
   Settings::SetDefault(Engine::UE::Resolution::Keys::UE_DRS_MAX_SCALE, std::clamp(config.default_max_screen_percentage, 50.f, 100.f));
}

ResolutionResult ApplyResolutionControls()
{
   ResolutionResult result;
   if (!Settings::Find(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION.key))
      return result;

   const int32_t setting_mode = std::clamp(Settings::Get(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION), 0, 2);
   const float raw_min = std::clamp(Settings::Get(Engine::UE::Resolution::Keys::UE_DRS_MIN_SCALE), 50.f, 100.f);
   const float raw_max = std::clamp(Settings::Get(Engine::UE::Resolution::Keys::UE_DRS_MAX_SCALE), 50.f, 100.f);
   const float min_scale = std::min(raw_min, raw_max);
   const float max_scale = std::max(raw_min, raw_max);
   // Game Default leaves the scales to the game
   const bool own_scales = setting_mode == 2;

   if (!Console::GetManager())
   {
      std::scoped_lock lock(status_mutex);
      g_resolution_status = "No console manager";
      if (!g_warned_no_console)
      {
         g_warned_no_console = true;
         Log::Warning("UE::Resolution: FConsoleManager unavailable, skipping resolution controls");
      }
      return result;
   }

   auto set = [&](const wchar_t* name, Console::Value value) {
      if (Console::Set(name, value))
         result.cvars_updated++;
   };

   int32_t effective_op_mode = 0;
   {
      std::scoped_lock lock(state_mutex);
      const std::optional<int32_t> live_op_mode = Console::Get<int32_t>(L"r.DynamicRes.OperationMode");
      if (!live_op_mode)
      {
         std::scoped_lock status_lock(status_mutex);
         if (!g_warned_no_drs_cvar)
         {
            g_warned_no_drs_cvar = true;
            Log::Warning("UE::Resolution: r.DynamicRes.OperationMode not found");
         }
      }
      if (!original_operation_mode && live_op_mode)
         original_operation_mode = *live_op_mode;

      if (setting_mode == 0) // Game Default
      {
         if (overrode_operation_mode && original_operation_mode)
         {
            set(L"r.DynamicRes.OperationMode", *original_operation_mode);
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
         set(L"r.DynamicRes.OperationMode", 0);
         overrode_operation_mode = true;
         effective_op_mode = 0;
      }
      else // Force On
      {
         set(L"r.DynamicRes.OperationMode", 2);
         overrode_operation_mode = true;
         effective_op_mode = 2;
      }
   }

   result.operation_mode = effective_op_mode;
   result.drs_active = effective_op_mode != 0;

   {
      std::scoped_lock lock(state_mutex);
      if (!original_drs_min)
         original_drs_min = Console::Get<float>(L"r.DynamicRes.MinScreenPercentage");
      if (!original_drs_max)
         original_drs_max = Console::Get<float>(L"r.DynamicRes.MaxScreenPercentage");
      if (!original_frame_time_budget)
         original_frame_time_budget = Console::Get<float>(L"r.DynamicRes.FrameTimeBudget");
      if (!own_scales && overrode_drs_bounds)
      {
         if (original_drs_min)
            set(L"r.DynamicRes.MinScreenPercentage", *original_drs_min);
         if (original_drs_max)
            set(L"r.DynamicRes.MaxScreenPercentage", *original_drs_max);
         overrode_drs_bounds = false;
      }
      if (result.drs_active && own_scales)
      {
         const float ratio = 100.f / min_scale;
         drs_samples = int32_t(std::ceil(8.f * ratio * ratio));
      }
      else
         drs_samples.reset();
      if (UpdateSamples())
         result.cvars_updated++;
   }

   if (result.drs_active)
   {
      result.tuning = ComputeDynamicResTuning(DetectTargetFps());
      if (own_scales)
      {
         set(L"r.DynamicRes.MinScreenPercentage", min_scale);
         set(L"r.DynamicRes.MaxScreenPercentage", max_scale);
         std::scoped_lock lock(state_mutex);
         overrode_drs_bounds = true;
      }
      // The heuristic aims at Luma's frame rate limit when there's one, the game's budget otherwise
      {
         std::scoped_lock lock(state_mutex);
         if (Settings::Get(Engine::UE::Resolution::Keys::UE_MAX_FPS) > 0.f)
         {
            set(L"r.DynamicRes.FrameTimeBudget", 1000.f / result.tuning.effective_fps);
            overrode_frame_time_budget = true;
         }
         else if (overrode_frame_time_budget && original_frame_time_budget)
         {
            set(L"r.DynamicRes.FrameTimeBudget", *original_frame_time_budget);
            overrode_frame_time_budget = false;
         }
      }
      set(L"r.DynamicRes.TargetedGPUHeadRoomPercentage", result.tuning.gpu_headroom_percent);
      set(L"r.DynamicRes.HistorySize", result.tuning.history_size);
      set(L"r.DynamicRes.MinResolutionChangePeriod", result.tuning.min_resolution_change_period);
      set(L"r.DynamicRes.MaxConsecutiveOverbudgetGPUFrameCount", result.tuning.max_consecutive_overbudget_frames);
      set(L"r.DynamicRes.ChangePercentageThreshold", result.tuning.change_percentage_threshold);
      set(L"r.DynamicRes.FrameWeightExponent", result.tuning.frame_weight_exponent);
      // Engine versions without this cvar ignore it.
      set(L"r.DynamicRes.IncreaseAmortizationBlendFactor", result.tuning.increase_amortization_blend_factor);
   }

   result.cvars_updated += ApplyMaxFps();
   result.applied = result.cvars_updated > 0;
   const std::string status_summary = !result.drs_active
      ? std::format("mode={}, drs=off (game default untouched={})", setting_mode, setting_mode == 0 && !result.applied)
      : !own_scales
      ? std::format("mode={}, drs=on (game scales, ~{:.0f} fps)", setting_mode, result.tuning.effective_fps)
      : std::format("mode={}, drs=on ({:.0f}-{:.0f}%, ~{:.0f} fps)", setting_mode, min_scale, max_scale, result.tuning.effective_fps);
   {
      std::scoped_lock lock(status_mutex);
      g_resolution_status = status_summary;
   }
   if (result.applied)
   {
      // A slider being dragged applies every frame: log what changed only
      const std::string summary = !result.drs_active
         ? std::string("dynamic resolution off (r.DynamicRes.OperationMode=0)")
         : !own_scales
         ? std::format("dynamic resolution active (OperationMode={}, game's scales, ~{:.0f} fps, headroom={:.0f}%, history={}, period={}, overbudget={})",
              effective_op_mode, result.tuning.effective_fps, result.tuning.gpu_headroom_percent, result.tuning.history_size,
              result.tuning.min_resolution_change_period, result.tuning.max_consecutive_overbudget_frames)
         : std::format("dynamic resolution active (OperationMode={}, scale={:.0f}-{:.0f}%, ~{:.0f} fps, headroom={:.0f}%, history={}, period={}, overbudget={})",
              effective_op_mode, min_scale, max_scale, result.tuning.effective_fps,
              result.tuning.gpu_headroom_percent, result.tuning.history_size, result.tuning.min_resolution_change_period,
              result.tuning.max_consecutive_overbudget_frames);
      std::scoped_lock lock(state_mutex);
      if (summary != last_summary)
      {
         last_summary = summary;
         Log::Info("UE::Resolution: {}", summary);
      }
   }
   return result;
}

std::optional<RenderSizeRange> GetRenderSizeRange(uint2 render_size, uint2 output_size)
{
   const int32_t mode = Console::Get<int32_t>(L"r.DynamicRes.OperationMode").value_or(2);
   const float min_scale = std::clamp(Console::Get<float>(L"r.DynamicRes.MinScreenPercentage").value_or(50.f) / 100.f, 0.5f, 1.f);
   const float max_scale = std::clamp(Console::Get<float>(L"r.DynamicRes.MaxScreenPercentage").value_or(100.f) / 100.f, min_scale, 1.f);
   const float scale = float(render_size.x) / float(std::max(output_size.x, 1u));
   if (mode == 0 || min_scale >= max_scale || scale <= min_scale - 0.01f)
      return std::nullopt;
   const auto scale_size = [&](float s) { return uint2{uint32_t(std::ceil(float(output_size.x) * s)), uint32_t(std::ceil(float(output_size.y) * s))}; };
   return RenderSizeRange{scale_size(min_scale), scale_size(max_scale)};
}

std::string GetResolutionStatus()
{
   if (!Settings::Find(Engine::UE::Resolution::Keys::UE_DYNAMIC_RESOLUTION.key))
      return "Skipped";
   std::scoped_lock lock(status_mutex);
   return g_resolution_status;
}

std::string GetConsoleTweaksStatus()
{
   std::scoped_lock lock(status_mutex);
   return g_tweaks_status;
}
} // namespace UE
} // namespace Engine
} // namespace Luma
