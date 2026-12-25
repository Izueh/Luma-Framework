#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "DeviceData/DeviceData.hpp"

namespace Luma {
namespace Engine {
namespace UE {

struct ResolutionConfig
{
   // Default mode: 0 = Game Default, 1 = Force Off, 2 = Force On
   int32_t default_dynamic_resolution_mode = 0;
   float default_min_screen_percentage = 50.f;
   float default_max_screen_percentage = 100.f;
};

struct DynamicResTuning
{
   float effective_fps = 60.f;
   float gpu_headroom_percent = 5.f;
   float change_percentage_threshold = 3.f;
   float frame_weight_exponent = 0.9f;
   float increase_amortization_blend_factor = 0.9f;
   int32_t history_size = 32;
   int32_t min_resolution_change_period = 16;
   int32_t max_consecutive_overbudget_frames = 4;
};

struct ResolutionResult
{
   bool applied = false;
   bool drs_active = false;
   uint32_t cvars_updated = 0;
   int32_t operation_mode = 0;
   DynamicResTuning tuning;
};

struct ConsoleTweaks
{
   bool default_aa = false;
   bool aa_method = false;
   bool quality = false;
   bool primary = false;
   bool secondary = false;
   int32_t shadow_base = 0;
   int32_t shadow_target = 0;
};

void RegisterConsoleTweaks();
void UpdateConsoleTweaks(ConsoleTweaks& state, uint32_t version, uint2 output, bool sr_active, bool enabled = true);

// Scale the heuristics to keep wall-clock hysteresis consistent across frame rates.
DynamicResTuning ComputeDynamicResTuning(float target_fps);

// Init only, before Luma.toml loads; subscribes a listener to apply edits live.
void EnableResolutionControls(const ResolutionConfig& config = {});

// Presenting thread, after console variables initialize (e.g. the on_init_swapchain event).
ResolutionResult ApplyResolutionControls();

// Presenting thread. SR takes precedence while active, then yields to the DRS floor.
void SyncTemporalAASamples(uint2 render_size, uint2 output_size, bool sr_active);

// The sizes the engine's dynamic resolution can render at, from its console variables. None when the resolution is fixed.
std::optional<RenderSizeRange> GetRenderSizeRange(uint2 render_size, uint2 output_size);
std::string GetResolutionStatus();
std::string GetConsoleTweaksStatus();
} // namespace UE
} // namespace Engine
} // namespace Luma
