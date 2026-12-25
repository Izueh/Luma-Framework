#ifndef _WIN64
#include "UE3RendererHooks.hpp"
#include "Engine/UE3/PlayerCamera.hpp"
#include "Log/Log.hpp"

#include <safetyhook.hpp>
#include <atomic>
#include <mutex>

namespace Luma::Engine::UE3::UE3RendererHooks {
namespace {

struct Layout : DiscoveredLayout
{
   uint32_t factory_offset{};
   bool wait_for_uber{};
   Overrides extra;
};

Layout layout;
const Layout* const profile = &layout;
std::atomic<bool> installed = false;
std::mutex camera_mutex;
PlayerCamera camera;

// Game and render threads can overlap. Only the copied matrix samples cross threads.
thread_local bool player = false, native_rect = false;
alignas(16) thread_local std::array<float, 16> projection_copy;
thread_local Phase phase = Phase::Idle;
thread_local FrameView frame;
thread_local uintptr_t renderer = 0;
thread_local bool resolved = false;

template <class T>
T& Field(uintptr_t object, size_t offset)
{
   return *reinterpret_cast<T*>(object + offset);
}

uintptr_t RegisterValue(const SafetyHookContext& ctx, uint32_t index)
{
   const uintptr_t registers[] = {ctx.eax, ctx.ecx, ctx.edx, ctx.ebx, ctx.esp, ctx.ebp, ctx.esi, ctx.edi};
   return registers[index];
}

void EnterPlayer(SafetyHookContext&)
{
   player = installed && Settings::IsEnabled() && Effects::SR::IsActive();
   native_rect = false;
}

void LeavePlayer(SafetyHookContext&) { player = false; }

void Scale(SafetyHookContext& ctx)
{
   // The receiver is the relocated GSystemSettings subobject. Don't apply
   // another scale on top of an existing game override or a tiled screenshot.
   native_rect = player && Field<float>(ctx.ecx, profile->percentage) == 100.f;
}

void Construct(SafetyHookContext& ctx)
{
   if (!player || !native_rect)
      return;
   // Immediately before CALL, esp points to arg 1. The decoded matrix argument determines the location of X/Y/SizeX/SizeY, ViewMatrix, ProjectionMatrix.
   auto* args = reinterpret_cast<uintptr_t*>(ctx.esp);
   const unsigned first = profile->construct_arg_offset;
   auto* rect = reinterpret_cast<float*>(args + first);
   const auto* projection = reinterpret_cast<const float*>(args[first + 5]);
   if (!args[1] || !projection || projection[11] != 1.f || projection[15] != 0.f ||
      projection[8] != 0.f || projection[9] != 0.f || rect[0] != 0.f || rect[1] != 0.f)
      return;
   std::scoped_lock lock(camera_mutex);
   if (rect[2] != float(camera.output.x) || rect[3] != float(camera.output.y) || !camera.output.y)
      return;
   if (!profile->screen_position_bias && camera.target.x != camera.output.x)
      return;
   const auto& sample = camera.Prepare(projection, args[1]);
   // Override only the constructor's arguments, never the projection local
   // subsequently used for canvas operations by CalcSceneView.
   projection_copy = sample.projection;
   args[first + 5] = reinterpret_cast<uintptr_t>(projection_copy.data());
   rect[2] = float(sample.size.x);
   rect[3] = float(sample.size.y);
}

void InitViews(SafetyHookContext& ctx)
{
   if (!installed)
      return;
   phase = Phase::Idle;
   resolved = false;
   frame = {};
   renderer = RegisterValue(ctx, profile->renderer_reg);
   if (Field<int>(renderer, profile->views + 4) != 1)
      return;
   const auto view = Field<uintptr_t>(renderer, profile->views);
   if (!view)
      return;
   const auto* rect = &Field<float>(view, profile->rect);
   if (rect[0] || rect[1] || !(rect[2] >= 1 && rect[2] <= 16384 && rect[3] >= 1 && rect[3] <= 16384))
      return;
   const Math::uint2 size{uint32_t(rect[2]), uint32_t(rect[3])};
   std::scoped_lock lock(camera_mutex);
   if (!camera.Capture(&Field<float>(view, profile->projection - 64), &Field<float>(view, profile->projection),
          Field<uintptr_t>(view, 4), size, frame.reprojection, frame.camera, frame.previous_jitter_pixels))
      return;
   frame.rect = {rect[2], rect[3], 0, 0};
   frame.has_view = true;
   frame.has_history = !frame.camera.camera_cut;
   phase = Phase::Scene;
}

uintptr_t scene_targets, velocity_args;
thread_local uintptr_t factory = 0;

// Dynamic DrawMesh has its argument on the stack. The static list hook
// runs before the mesh register is pushed for the virtual call.
void DynamicMesh(SafetyHookContext& ctx)
{
   if (phase == Phase::Velocity)
      factory = Field<uintptr_t>(Field<uintptr_t>(ctx.esp, 0), profile->factory_offset);
}

void StaticMesh(SafetyHookContext& ctx)
{
   if (phase == Phase::Velocity)
      factory = Field<uintptr_t>(RegisterValue(ctx, profile->extra.static_mesh_reg), profile->factory_offset);
}

void EndMesh(SafetyHookContext&) { factory = 0; }

thread_local uint8_t* forced_flags = nullptr;
thread_local uint8_t saved_flags = 0;

void AllocateVelocity(SafetyHookContext& ctx)
{
   // Allocation can precede provider selection. Keep the native surface available
   // across SR toggles without changing the game's motion blur setting.
   if (installed)
      ctx.eflags &= ~0x40u; // fall through the allocation JE
}

bool WantVelocity()
{
   return phase == Phase::Scene && frame.has_view && Settings::IsEnabled() && Effects::SR::IsActive() &&
      Field<uintptr_t>(scene_targets, profile->velocity_surface);
}

void VelocityGate(SafetyHookContext& ctx)
{
   if (WantVelocity())
      ctx.eip = velocity_args; // skip CMP/JE only, retain the DPG argument and this
}

void EnterVelocity(SafetyHookContext& ctx)
{
   if (ctx.ecx != renderer || !WantVelocity())
      return;
   const auto view = Field<uintptr_t>(renderer, profile->views);
   forced_flags = &Field<uint8_t>(view, profile->velocity_flags);
   saved_flags = *forced_flags;
   *forced_flags = uint8_t((saved_flags | profile->velocity_enable) & ~profile->velocity_skip);
   phase = Phase::Velocity;
}

void LeaveVelocity(SafetyHookContext&)
{
   if (phase != Phase::Velocity)
      return;
   const auto mask = profile->velocity_enable | profile->velocity_skip;
   *forced_flags = uint8_t((*forced_flags & ~mask) | (saved_flags & mask));
   forced_flags = nullptr;
   phase = Phase::Scene;
}

void Resolve(SafetyHookContext& ctx)
{
   if (phase != Phase::Scene)
      return;
   phase = Phase::Resolve;
   if (profile->txaa && Settings::IsEnabled() && Effects::SR::IsActive())
      Field<uint32_t>(ctx.esp, 4) = 0; // ResolveSceneColor(rect, useTXAA)
}

void FinishScene()
{
   phase = Phase::Post;
   resolved = profile->extra.on_post_scene && profile->extra.on_post_scene(frame);
   if (!resolved)
      return;
   std::scoped_lock lock(camera_mutex);
   if (!profile->screen_position_bias || (frame.rect.x == camera.output.x && frame.rect.y == camera.output.y))
      return;
   const auto view = Field<uintptr_t>(renderer, profile->views);
   // FSceneView's float rect is followed by the integer render-target rect.
   auto* rect = &Field<float>(view, profile->rect);
   auto* target = &Field<uint32_t>(view, profile->rect + 16);
   // Preserve the engine's texel-center correction (including D3D9's
   // half pixel). The bias is stored in Y,X order after the signed scales.
   auto& bias = Field<Math::float4>(view, profile->screen_position_bias);
   bias.z += 0.5f + bias.y;
   bias.w += 0.5f - bias.x;
   bias.x = 0.5f;
   bias.y = -0.5f;
   rect[2] = float(target[2] = camera.output.x);
   rect[3] = float(target[3] = camera.output.y);
   frame.post_scale = {frame.rect.x / rect[2], frame.rect.y / rect[3]};
}

void Post(SafetyHookContext& ctx)
{
   if (ctx.ecx != renderer || (phase != Phase::Resolve && phase != Phase::Scene))
      return;
   // When the renderer skips its last resolve, wait for the view-specific Uber
   // callback. The wrapper may still be submitting scene draws.
   if (profile->wait_for_uber && phase == Phase::Scene)
      return;
   FinishScene();
}

void Uber(SafetyHookContext& ctx)
{
   // DPG and FViewInfo are stack arguments two and three after the prologue.
   if (phase == Phase::Scene && Field<uint32_t>(ctx.ebp, 12) == profile->post_dpg &&
      Field<uintptr_t>(ctx.ebp, 16) == Field<uintptr_t>(renderer, profile->views))
      FinishScene();
}

void Fxaa(SafetyHookContext& ctx)
{
   // Override the local quality load, preserving the user's global AA preference.
   if (phase == Phase::Post && resolved)
      ctx.ecx = 0;
}

// These are the JBE accepting a non-default instance scale and the
// JA/JB rejecting zero scale. Preserve proxy, visibility and DPG tests.
void Eligibility(SafetyHookContext& ctx)
{
   if (phase == Phase::Velocity)
      ctx.eflags |= 0x40;
}

void AllowScale(SafetyHookContext& ctx)
{
   if (phase == Phase::Velocity)
      ctx.eflags = (ctx.eflags | 0x40u) & ~1u;
}
} // namespace

bool Install(const Overrides& build)
{
   static std::mutex mutex;
   std::scoped_lock lock(mutex);
   if (installed)
      return true;
   auto image = UE3Discovery::MainModule();
   Layout x{};
   if (!image.FindScreenScale(x) || !image.FindSceneViewCtor(x) || !image.FindVelocityPipeline(x) ||
      !image.FindResolveToPost(x) || !image.FindInitViews(x))
      return false;
   auto select = [&](Site site, uint32_t& address) {
      if (!site.pattern.empty())
         address = image.Unique(site);
      return address != 0;
   };
   if (!select(build.player, x.player) || !select(build.scale, x.scale) || !select(build.construct, x.construct) ||
      !select(build.init_views, x.init_views) || !select(build.velocity, x.velocity) ||
      !select(build.resolve, x.resolve) || !select(build.post, x.post))
      return false;
   if (!build.eligibility.pattern.empty() && !select(build.eligibility, x.eligibility))
      return false;
   x.views = build.views.value_or(x.views);
   x.rect = build.rect.value_or(x.rect);
   x.projection = build.projection.value_or(x.projection);
   x.percentage = build.percentage.value_or(x.percentage);
   x.screen_position_bias = build.screen_position_bias.value_or(x.screen_position_bias);
   x.construct_arg_offset = build.construct_arg_offset.value_or(x.construct_arg_offset);
   x.renderer_reg = build.renderer_reg.value_or(x.renderer_reg);
   x.post_dpg = build.post_dpg.value_or(x.post_dpg);
   x.txaa = build.txaa.value_or(x.txaa);
   x.wait_for_uber = !build.uber.pattern.empty();
   x.factory_offset = build.factory_offset;
   x.extra = build;
   if (x.renderer_reg > 7 || build.static_mesh_reg > 7 || x.projection < 64)
      return false;
   layout = x;
   scene_targets = x.targets;
   velocity_args = x.velocity_args;
   std::vector<SafetyHookMid> pending;
   auto hook = [&](uint32_t address, safetyhook::MidHookFn fn) {
      return bool(pending.emplace_back(safetyhook::create_mid(reinterpret_cast<void*>(address), fn)));
   };
   auto optional = [&](Site site, safetyhook::MidHookFn fn, unsigned offset = 0, unsigned length = 0) {
      if (site.pattern.empty())
         return true;
      auto address = image.Unique(site);
      return address && hook(address + offset, fn) && (!length || hook(address + length, EndMesh));
   };
   const auto dynamic = image.Unique(build.dynamic_mesh);
   const auto draw = dynamic ? dynamic + 5 + Field<uint32_t>(dynamic, 1) : 0;
   if (!hook(x.allocation_branch, AllocateVelocity) || !hook(x.gate, VelocityGate) ||
      !hook(x.velocity, EnterVelocity) || !hook(x.velocity + 5, LeaveVelocity) ||
      (x.eligibility && !hook(x.eligibility, Eligibility)) ||
      !hook(x.player, EnterPlayer) || !hook(x.player + 5, LeavePlayer) || !hook(x.scale + 5, Scale) ||
      !hook(x.construct, Construct) || !hook(x.init_views + 5, InitViews) ||
      !hook(x.resolve, Resolve) || !hook(x.post, Post) ||
      !optional(build.fxaa, Fxaa, 6) || !optional(build.uber, Uber) ||
      !optional(build.scale_reject, AllowScale) || !optional(build.secondary_reject, AllowScale) ||
      !optional(build.dynamic_mesh, DynamicMesh, 0, 5) || !optional(build.static_mesh, StaticMesh, 0, build.static_call_length))
      return false;
   if (build.on_install_extra && !build.on_install_extra(image, draw))
      return false;
   static std::vector<SafetyHookMid> hooks;
   hooks = std::move(pending);
   Log::Info("UE3: hooks installed (player=0x{:X}, init_views=0x{:X}, velocity=0x{:X}, post=0x{:X}, wait_uber={})",
      x.player, x.init_views, x.velocity, x.post, x.wait_for_uber);
   installed = true;
   return true;
}

Math::uint2 BeginFrame(Math::uint2 output, bool evaluated, float percentage)
{
   std::scoped_lock lock(camera_mutex);
   phase = Phase::Idle;
   frame = {};
   factory = 0;
   if (installed && profile->extra.on_frame_begin)
      profile->extra.on_frame_begin();
   camera.Begin(output, evaluated, percentage);
   return camera.target;
}

void SceneDraw(const Game::D3D11::Call& call)
{
   if (installed && phase == Phase::Scene && profile->extra.on_scene_draw)
      profile->extra.on_scene_draw(call);
}

uint64_t CurrentFactory()
{
   return factory && profile->extra.on_velocity_draw ? profile->extra.on_velocity_draw(factory) : factory;
}

Phase CurrentPhase() { return phase; }

const FrameView& CurrentView() { return frame; }
} // namespace Luma::Engine::UE3::UE3RendererHooks
#endif
