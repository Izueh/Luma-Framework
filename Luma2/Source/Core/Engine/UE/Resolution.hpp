#pragma once

#include <cstdint>

// Generic Unreal Engine dynamic resolution scaling (DRS) controls via Engine::UE::Console.
// Registers user-facing settings under the "Resolution" category and automatically applies modern UE
// anti-oscillation DRS heuristics derived from the game's own frame-time budget whenever DRS is active.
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

// Pure helper: computes modern UE anti-oscillation DRS heuristics scaled to `target_fps`
// (keeping wall-clock hysteresis consistent across 30/60/90/120+ FPS targets).
DynamicResTuning ComputeDynamicResTuning(float target_fps);

// Registers the UE dynamic resolution settings under the "Resolution" category and subscribes
// a change listener to push edits live through Engine::UE::Console. Call during Game::Init() so Luma.toml loads them.
void EnableResolutionControls(const ResolutionConfig& config = {});

// Applies the current Resolution settings and automatic DRS improvements to UE's console variables via Engine::UE::Console.
// Call once console variables are initialized (e.g. OnInitSwapchain). Safe from any thread.
ResolutionResult ApplyResolutionControls();
} // namespace UE
} // namespace Engine
} // namespace Luma
