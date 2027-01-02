#pragma once
#include "Luma.hpp"
#include "Engine/UE3/TemporalView.hpp"
#include "Engine/UE3/UE3Discovery.hpp"
#include <optional>

namespace Luma::Engine::UE3 {

struct FrameView
{
   Engine::UE3::ShaderMatrix reprojection = Engine::UE3::SHADER_IDENTITY;
   Math::float4 rect = {1.f, 1.f, 0.f, 0.f};
   Math::float2 previous_jitter_pixels = {};
   Math::float2 post_scale = {1.f, 1.f};
   Camera camera = {};
   bool has_view = false;
   bool has_history = false;
};

#ifndef _WIN64
enum class Phase
{
   Idle,
   Scene,
   Velocity,
   Resolve,
   Post
};

struct Overrides
{
   Site player{}, scale{}, construct{}, init_views{}, velocity{}, eligibility{}, resolve{}, post{}, fxaa{}, uber{};
   Site scale_reject{}, secondary_reject{}, dynamic_mesh{}, static_mesh{};
   uint32_t factory_offset{}, static_call_length{}, static_mesh_reg{};
   std::optional<uint32_t> views, rect, projection, percentage, screen_position_bias, construct_arg_offset;
   std::optional<bool> txaa;
   std::optional<uint32_t> post_dpg, renderer_reg;
   bool (*on_install_extra)(const UE3Discovery&, uintptr_t) = nullptr;
   void (*on_frame_begin)() = nullptr;
   void (*on_scene_draw)(const Game::D3D11::Call&) = nullptr;
   uint64_t (*on_velocity_draw)(uintptr_t) = nullptr;
   bool (*on_post_scene)(const FrameView&) = nullptr;
};

namespace UE3RendererHooks {

bool Install(const Overrides&);
Math::uint2 BeginFrame(Math::uint2 output, bool evaluated, float percentage);
Phase CurrentPhase();
uint64_t CurrentFactory();
const FrameView& CurrentView();
void SceneDraw(const Game::D3D11::Call&);
} // namespace UE3RendererHooks
#endif
} // namespace Luma::Engine::UE3
