#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

#include "DeviceData/DeviceData.hpp"

namespace Luma {
namespace Engine {
namespace UE {

// Percentages of the output resolution. Per axis, UE's TAAU doesn't go below 50%, its TSR goes down to 25%.
inline constexpr float MIN_SCALE_PERCENT = 25.f;
inline constexpr float MAX_SCALE_PERCENT = 100.f;
inline constexpr float TAAU_MIN_SCALE_PERCENT = 50.f;

struct ResolutionConfig
{
   // Default mode: 0 = Game Default, 1 = Off, 2 = On
   int32_t default_dynamic_resolution_mode = 0;
   float default_min_screen_percentage = TAAU_MIN_SCALE_PERCENT;
   float default_max_screen_percentage = MAX_SCALE_PERCENT;
   bool allow_screen_percentage = true;
};

struct ConsoleTweaks
{
   bool default_aa = false;
   bool aa_method = false;
   bool taa_algorithm = false;
   bool taa_upsampling = false;
   bool quality = false;
   bool primary = false;
   bool secondary = false;
   bool motion_blur = false;
   bool post_process_compute = false;
   bool motion_blur_compute = false;
   std::array<bool, 5> disable_native_sr{};
   int32_t shadow_base = 0;
   int32_t shadow_target = 0;
};

void RegisterConsoleTweaks();
void UpdateConsoleTweaks(ConsoleTweaks& state, uint2 output, bool sr_active, bool enabled = true);

// Init only, before Luma.toml loads; subscribes a listener to apply edits live.
void EnableResolutionControls(const ResolutionConfig& config = {});

// Once on the first device, after the console manager is initialized: scans the game's code for dynamic resolution targets.
void InitializeDynamicResolution();

// Presenting thread, after console variables initialize (e.g. the on_init_swapchain event).
void ApplyResolutionControls();

// Presenting thread, every frame: applies the controls once console variables are ready and whenever the scaling mode changes, finishes enabling
// dynamic resolution once the engine exists, follows the game's frame rate limit and gives the engine the GPU's busy time.
void UpdateDynamicResolution(const DeviceData& device_data);

// Observe actual ViewBuffer render vs swapchain output sizes to verify DRS support at runtime.
void ObserveDrsRuntime(uint2 render_size, uint2 output_size);

// UpdateConsoleTweaks keeps the post-process passes on pixel shaders while early post-process scaling is active.
void SetEarlyScalingFallbackActive(bool active);

// Presenting thread. SR takes precedence while active, then yields to DRS / ScreenPercentage floor.
void SyncTemporalAASamples(uint2 render_size, uint2 output_size, bool sr_active);

// The sizes the engine's dynamic resolution can render at, from its console variables. None when the resolution is fixed.
std::optional<RenderSizeRange> GetRenderSizeRange(uint2 render_size, uint2 output_size);
std::string GetResolutionStatus();
std::string GetConsoleTweaksStatus();
} // namespace UE
} // namespace Engine
} // namespace Luma
