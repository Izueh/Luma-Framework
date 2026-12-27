#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12MirrorsInternal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Mirrors {
namespace {

using namespace D3D12;
using Internal::BarrierTransition;
using Internal::InPlaceTarget;
using Internal::ListState;
using Internal::NO_SCALE;
using Internal::OwnedResource;
using Internal::ResourceMirrorState;
using Internal::ResourceScaledMirrorState;
using Internal::Slot;
using Internal::TrackedResourceState;

struct ChainPlan
{
   const std::optional<Chains::Seed>& seed;
   const ResourceMirrorState* source = nullptr;
   Chains::Origin origin = {};
   Upgrade::FrameState frame_state = {};
   bool can_scale = false;
};

// The scaled values the list has bound for the game's (`scale` 1: the game's)
void BindInPlaceViewports(ID3D12GraphicsCommandList* command_list, ListState& state)
{
   const UINT count = state.in_place_viewport_count;
   if (count == 0)
      return;
   std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports = state.in_place_viewports;
   for (UINT i = 0; i < count && state.in_place_scale != NO_SCALE; i++)
   {
      const D3D12_VIEWPORT& game = state.in_place_viewports[i];
      const Scaling::Viewport scaled = Scaling::RescaleViewport({game.TopLeftX, game.TopLeftY, game.Width, game.Height, game.MinDepth, game.MaxDepth}, state.in_place_scale);
      viewports[i] = {scaled.x, scaled.y, scaled.width, scaled.height, scaled.min_depth, scaled.max_depth};
   }
   Hooks::Scope::Guard scope;
   command_list->RSSetViewports(count, viewports.data());
   Draw::D3D12::RecordViewports(command_list, count, viewports.data());
}

void BindInPlaceScissors(ID3D12GraphicsCommandList* command_list, ListState& state)
{
   const UINT count = state.in_place_scissor_count;
   if (count == 0)
      return;
   std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> rects = state.in_place_scissors;
   for (UINT i = 0; i < count && state.in_place_scale != NO_SCALE; i++)
   {
      const D3D12_RECT& game = state.in_place_scissors[i];
      const Scaling::Rect scaled = Scaling::RescaleRect({game.left, game.top, game.right, game.bottom}, state.in_place_scale);
      rects[i] = {scaled.left, scaled.top, scaled.right, scaled.bottom};
   }
   Hooks::Scope::Guard scope;
   command_list->RSSetScissorRects(count, rects.data());
   Draw::D3D12::RecordScissorRects(command_list, count, rects.data());
}

const Upgrade::TextureInfo* GetInfo(const ResourceMirrorState* mirror)
{
   return mirror ? &mirror->info : nullptr;
}

ID3D12Resource* ResolveOriginalResource(uint64_t handle)
{
   if (ID3D12Resource* res = Internal::FindUnmirroredViewResource(handle))
      return res;
   if (const std::shared_ptr<Slot> slot = Internal::FindSlot(handle); slot && !slot->sampler)
      return slot->original_resource;
   return nullptr;
}

void SwapRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE*& render_targets, BOOL& single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE*& depth_stencil, Shaders::Database::D3D12::TargetFormats& formats)
{
   formats = {};
   count = render_targets ? std::min<UINT>(count, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) : 0;
   thread_local std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> swapped;
   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> game_handles = {};
   std::array<std::shared_ptr<Slot>, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> slots;
   std::array<Math::uint2, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> sizes = {};
   const uint64_t increment = Internal::GetCachedIncrement(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   const bool viewports_only = Scaling::GetOptions().mode == Scaling::Mode::ViewportsOnly;
   bool any = false;
   bool any_live = false;
   for (UINT i = 0; i < count; i++)
   {
      game_handles[i] = single_range ? D3D12_CPU_DESCRIPTOR_HANDLE{SIZE_T(render_targets->ptr + i * increment)} : render_targets[i];
      slots[i] = Internal::FindSlot(game_handles[i].ptr);
      any |= slots[i] != nullptr;
      any_live |= slots[i] && slots[i]->content;
   }
   for (UINT i = 0; i < count && (any_live || (viewports_only && i == 0)); i++)
   {
      if (slots[i])
         sizes[i] = slots[i]->size;
      else if (ID3D12Resource* resource = Internal::FindUnmirroredViewResource(game_handles[i].ptr))
      {
         const D3D12_RESOURCE_DESC desc = resource->GetDesc();
         sizes[i] = {uint32_t(desc.Width), desc.Height};
      }
   }
   if (any_live)
   {
      // Scaled or not together
      const Math::uint2 size = std::ranges::find_if(slots, [](const std::shared_ptr<Slot>& slot) { return slot && slot->content; })->get()->size;
      for (UINT i = 0; i < count; i++)
         any_live &= game_handles[i].ptr == 0 || sizes[i] == size;
      for (UINT i = 0; i < count && !any_live; i++)
         slots[i] = Internal::FindUnscaledSlot(game_handles[i].ptr);
   }
   const std::shared_ptr<Slot> depth_slot = depth_stencil ? Internal::FindSlot(depth_stencil->ptr) : nullptr;
   if (ListState* state = command_list && (Scaling::IsNeeded() || Chains::IsNeeded()) ? Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list) : nullptr)
   {
      ComPtr<ID3D12Device> device;
      if (Scaling::IsAnyActive())
         command_list->GetDevice(IID_PPV_ARGS(&device));
      state->game_render_targets = game_handles;
      state->game_render_target_count = count;
      state->game_depth_stencil = depth_stencil ? *depth_stencil : D3D12_CPU_DESCRIPTOR_HANDLE{};
      state->target_window = Scaling::GetActiveWindow(device.Get());
      state->target_windowed = any_live;
      state->target_scale = depth_slot ? depth_slot->scale : NO_SCALE;
      if (const auto scaled = std::ranges::find_if(slots, [](const std::shared_ptr<Slot>& slot) { return slot && slot->scale != NO_SCALE; }); scaled != slots.end())
         state->target_scale = (*scaled)->scale;
      state->rtv0_size = viewports_only ? sizes[0] : Math::uint2{};
   }
   if (any_live)
   {
      // The depth isn't scaled
      depth_stencil = nullptr;
   }
   else if (depth_slot)
   {
      thread_local D3D12_CPU_DESCRIPTOR_HANDLE depth;
      depth.ptr = SIZE_T(depth_slot->handle);
      depth_stencil = &depth;
      formats.depth = depth_slot->format;
   }
   if (!any)
      return;
   for (UINT i = 0; i < count; i++)
   {
      swapped[i] = slots[i] ? D3D12_CPU_DESCRIPTOR_HANDLE{SIZE_T(slots[i]->handle)} : game_handles[i];
      if (slots[i])
         formats.render_targets[i] = slots[i]->format;
   }
   render_targets = swapped.data();
   single_range = FALSE;
}

void RecordViewports(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_VIEWPORT*& viewports)
{
   ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
   if (!state || !viewports)
      return;
   const UINT clamped = std::min<UINT>(count, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
   state->scaling.viewports_scaled = false;
   state->scaling.game_viewport_count = clamped;
   std::copy_n(viewports, clamped, state->scaling.game_viewports.begin());

   if (!Scaling::IsNeeded() || !Scaling::IsEnabled() || !Scaling::GetOptions().scale_viewports || clamped == 0)
      return;
   thread_local std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scaled;
   if (Scaling::GetOptions().mode == Scaling::Mode::ViewportsOnly)
   {
      ComPtr<ID3D12Device> device;
      if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
         return;
      if (Scaling::CheckCrossThreadOverlap(device.Get()))
      {
         state->scaling.cross_thread_overlap = true;
         return;
      }
      if (!Scaling::IsActiveOnCurrentThread(device.Get()))
         return;
      const Math::uint2 target = Scaling::GetTargetResolution(device.Get());
      if (target.x == 0 || target.y == 0 || (state->rtv0_size.x != 0 && (state->rtv0_size.x != target.x || state->rtv0_size.y != target.y)))
         return;
      const D3D12_VIEWPORT full = {0.f, 0.f, float(target.x), float(target.y), 0.f, 1.f};
      const bool already_full = clamped == 1 && viewports[0].TopLeftX == full.TopLeftX && viewports[0].TopLeftY == full.TopLeftY && viewports[0].Width == full.Width &&
         viewports[0].Height == full.Height && viewports[0].MinDepth == full.MinDepth && viewports[0].MaxDepth == full.MaxDepth;
      if (!already_full)
      {
         scaled[0] = full;
         count = 1;
         state->scaling.viewport_scale = {full.Width / std::max(viewports[0].Width, 1.f), full.Height / std::max(viewports[0].Height, 1.f)};
         viewports = scaled.data();
         state->scaling.viewports_scaled = true;
         Scaling::CountViewportRescale();
      }
   }
   else if (state->target_scale != NO_SCALE)
   {
      for (UINT i = 0; i < clamped; i++)
      {
         const Scaling::Viewport r = Scaling::RescaleViewport(
            {viewports[i].TopLeftX, viewports[i].TopLeftY, viewports[i].Width, viewports[i].Height, viewports[i].MinDepth, viewports[i].MaxDepth}, state->target_scale);
         scaled[i] = {r.x, r.y, r.width, r.height, r.min_depth, r.max_depth};
      }
      viewports = scaled.data();
      state->scaling.viewports_scaled = true;
      state->scaling.viewport_scale = state->target_scale;
      Scaling::CountViewportRescale();
   }
}

void RecordScissorRects(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_RECT*& rects)
{
   ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
   if (!state || !rects)
      return;
   const UINT clamped = std::min<UINT>(count, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
   state->scaling.scissors_scaled = false;
   state->scaling.game_scissor_count = clamped;
   std::copy_n(rects, clamped, state->scaling.game_scissors.begin());

   if (!Scaling::IsNeeded() || !Scaling::IsEnabled() || !Scaling::GetOptions().scale_scissors || clamped == 0)
      return;
   thread_local std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scaled;
   if (Scaling::GetOptions().mode == Scaling::Mode::ViewportsOnly)
   {
      ComPtr<ID3D12Device> device;
      if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
         return;
      if (Scaling::CheckCrossThreadOverlap(device.Get()))
      {
         state->scaling.cross_thread_overlap = true;
         return;
      }
      if (!Scaling::IsActiveOnCurrentThread(device.Get()))
         return;
      const Math::uint2 target = Scaling::GetTargetResolution(device.Get());
      if (target.x == 0 || target.y == 0 || (state->rtv0_size.x != 0 && (state->rtv0_size.x != target.x || state->rtv0_size.y != target.y)))
         return;
      const D3D12_RECT full = {0, 0, LONG(target.x), LONG(target.y)};
      const bool already_full = clamped == 1 && rects[0].left == full.left && rects[0].top == full.top && rects[0].right == full.right && rects[0].bottom == full.bottom;
      if (!already_full)
      {
         scaled[0] = full;
         count = 1;
         rects = scaled.data();
         state->scaling.scissors_scaled = true;
         Scaling::CountScissorRescale();
      }
   }
   else if (state->target_scale != NO_SCALE)
   {
      for (UINT i = 0; i < clamped; i++)
      {
         const Scaling::Rect r = Scaling::RescaleRect({rects[i].left, rects[i].top, rects[i].right, rects[i].bottom}, state->target_scale);
         scaled[i] = {r.left, r.top, r.right, r.bottom};
      }
      rects = scaled.data();
      state->scaling.scissors_scaled = true;
      state->scaling.scissor_scale = state->target_scale;
      Scaling::CountScissorRescale();
   }
}

void BindInPlaceTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil, Shaders::Database::D3D12::TargetFormats& formats)
{
   if (!command_list || !HasAnyInPlace())
      return;
   Math::float2 scale = NO_SCALE;
   if (Internal::HasInPlaceTargets())
   {
      uint64_t increment = 0;
      if (render_targets && single_range && count > 1)
      {
         ComPtr<ID3D12Device> device;
         if (SUCCEEDED(command_list->GetDevice(IID_PPV_ARGS(&device))))
            increment = Internal::GetIncrement(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      }
      count = render_targets ? std::min<UINT>(count, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) : 0;
      for (UINT i = 0; i < count; i++)
      {
         const SIZE_T handle = single_range ? SIZE_T(render_targets->ptr + i * increment) : render_targets[i].ptr;
         if (single_range && i > 0 && increment == 0)
            break;
         if (const std::optional<InPlaceTarget> target = Internal::FindInPlaceTarget(handle))
         {
            if (formats.render_targets[i] == DXGI_FORMAT_UNKNOWN)
               formats.render_targets[i] = target->format;
            if (scale == NO_SCALE)
               scale = target->scale;
         }
      }
      if (depth_stencil)
      {
         if (const std::optional<InPlaceTarget> target = Internal::FindInPlaceTarget(depth_stencil->ptr))
         {
            if (formats.depth == DXGI_FORMAT_UNKNOWN)
               formats.depth = target->format;
            if (scale == NO_SCALE)
               scale = target->scale;
         }
      }
   }
   if (!HasAnyResizedInPlace())
      return;
   ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
   if (!state || state->in_place_scale == scale)
      return;
   state->in_place_scale = scale;
   BindInPlaceViewports(command_list, *state);
   BindInPlaceScissors(command_list, *state);
}

void ScaleInPlaceViewports(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_VIEWPORT*& viewports)
{
   if (!viewports || !HasAnyResizedInPlace())
      return;
   ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
   if (!state)
      return;
   state->in_place_viewport_count = std::min<UINT>(count, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
   std::copy_n(viewports, state->in_place_viewport_count, state->in_place_viewports.begin());
   if (state->in_place_scale == NO_SCALE)
      return;
   thread_local std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scaled;
   for (UINT i = 0; i < state->in_place_viewport_count; i++)
   {
      const D3D12_VIEWPORT& game = viewports[i];
      const Scaling::Viewport rescaled = Scaling::RescaleViewport({game.TopLeftX, game.TopLeftY, game.Width, game.Height, game.MinDepth, game.MaxDepth}, state->in_place_scale);
      scaled[i] = {rescaled.x, rescaled.y, rescaled.width, rescaled.height, rescaled.min_depth, rescaled.max_depth};
   }
   count = state->in_place_viewport_count;
   viewports = scaled.data();
   Scaling::CountViewportRescale();
}

void ScaleInPlaceScissors(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_RECT*& rects)
{
   if (!rects || !HasAnyResizedInPlace())
      return;
   ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
   if (!state)
      return;
   state->in_place_scissor_count = std::min<UINT>(count, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
   std::copy_n(rects, state->in_place_scissor_count, state->in_place_scissors.begin());
   if (state->in_place_scale == NO_SCALE)
      return;
   thread_local std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scaled;
   for (UINT i = 0; i < state->in_place_scissor_count; i++)
   {
      const Scaling::Rect rescaled = Scaling::RescaleRect({rects[i].left, rects[i].top, rects[i].right, rects[i].bottom}, state->in_place_scale);
      scaled[i] = {rescaled.left, rescaled.top, rescaled.right, rescaled.bottom};
   }
   count = state->in_place_scissor_count;
   rects = scaled.data();
   Scaling::CountScissorRescale();
}

// The game's viewports and scissors at the scale of the bound targets, or as they were once those aren't scaled
void ApplyTargetScale(ID3D12GraphicsCommandList* command_list, ListState& state)
{
   ListScalingSnapshot& scaling = state.scaling;
   if (state.in_place_scale != NO_SCALE)
   {
      // Already in the size of the in-place target
      scaling.viewports_scaled = false;
      scaling.scissors_scaled = false;
      return;
   }
   const Math::float2 scale = state.target_scale;
   const bool scaled = scale != NO_SCALE;
   Hooks::Scope::Guard scope;
   if (Scaling::GetOptions().scale_viewports && scaling.game_viewport_count > 0 && (scaling.viewports_scaled ? scaling.viewport_scale : NO_SCALE) != scale)
   {
      std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports = scaling.game_viewports;
      for (UINT i = 0; scaled && i < scaling.game_viewport_count; i++)
      {
         const D3D12_VIEWPORT& game = scaling.game_viewports[i];
         const Scaling::Viewport rescaled = Scaling::RescaleViewport({game.TopLeftX, game.TopLeftY, game.Width, game.Height, game.MinDepth, game.MaxDepth}, scale);
         viewports[i] = {rescaled.x, rescaled.y, rescaled.width, rescaled.height, rescaled.min_depth, rescaled.max_depth};
      }
      command_list->RSSetViewports(scaling.game_viewport_count, viewports.data());
      Draw::D3D12::RecordViewports(command_list, scaling.game_viewport_count, viewports.data());
      scaling.viewports_scaled = scaled;
      scaling.viewport_scale = scale;
      Scaling::CountViewportRescale();
   }
   if (Scaling::GetOptions().scale_scissors && scaling.game_scissor_count > 0 && (scaling.scissors_scaled ? scaling.scissor_scale : NO_SCALE) != scale)
   {
      std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> rects = scaling.game_scissors;
      for (UINT i = 0; scaled && i < scaling.game_scissor_count; i++)
      {
         const D3D12_RECT& game = scaling.game_scissors[i];
         const Scaling::Rect rescaled = Scaling::RescaleRect({game.left, game.top, game.right, game.bottom}, scale);
         rects[i] = {rescaled.left, rescaled.top, rescaled.right, rescaled.bottom};
      }
      command_list->RSSetScissorRects(scaling.game_scissor_count, rects.data());
      Draw::D3D12::RecordScissorRects(command_list, scaling.game_scissor_count, rects.data());
      scaling.scissors_scaled = scaled;
      scaling.scissor_scale = scale;
      Scaling::CountScissorRescale();
   }
}

// As if the game bound its targets now
void SwapBoundTargets(ID3D12GraphicsCommandList* command_list, const ListState& state)
{
   const std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> handles = state.game_render_targets;
   const D3D12_CPU_DESCRIPTOR_HANDLE depth = state.game_depth_stencil;
   const UINT count = state.game_render_target_count;
   const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets = count > 0 ? handles.data() : nullptr;
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil = depth.ptr ? &depth : nullptr;
   BOOL single_range = FALSE;
   Shaders::Variants::D3D12::SetTargetFormats(command_list, BindRenderTargets(command_list, count, render_targets, single_range, depth_stencil, true));
   {
      Hooks::Scope::Guard scope;
      command_list->OMSetRenderTargets(count, render_targets, single_range, depth_stencil);
   }
   Draw::D3D12::RecordRenderTargets(command_list, count, render_targets, single_range, depth_stencil);
   Database::D3D12::SetRenderTargets(command_list, count, render_targets, single_range, depth_stencil);
}

bool IsOutputSized(const ResourceMirrorState& mirror, const Upgrade::FrameState& frame_state)
{
   return mirror.is_scaled || (mirror.info.width == frame_state.output.x && mirror.info.height == frame_state.output.y);
}

// The best mirror among those the shader reads
const ResourceMirrorState* FindChainSource(ID3D12GraphicsCommandList* command_list, bool is_dispatch)
{
   if (!HasAnyMirrors())
      return nullptr;
   const auto priority = [](const ResourceMirrorState& mirror) {
      return (Utils::Format::DXGI::IsRgba(mirror.info.format, true) ? 3 : 1) + (mirror.is_scaled ? 1 : 0);
   };
   const ResourceMirrorState* source = nullptr;
   Database::D3D12::ForEachBoundTexture(command_list, is_dispatch ? ShaderStage::Compute : ShaderStage::Pixel, D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
      [&](UINT, ID3D12Resource* resource) {
         const ResourceMirrorState* candidate = FindActiveMirrorState<OwnedResource>(resource);
         if (candidate && !candidate->original_info.depth_stencil && (!source || priority(*candidate) > priority(*source)))
            source = candidate;
      });
   return source;
}

// Whether a draw into the target keeps some of what it held
bool KeepsTargetContent(const Shaders::Database::D3D12::Pipeline* pipeline, UINT target)
{
   const std::optional<Shaders::Database::D3D12::GraphicsState> state =
      pipeline && pipeline->desc ? Shaders::Database::D3D12::GetGraphicsState(*pipeline->desc) : std::nullopt;
   if (!state)
      return true;
   const D3D12_RENDER_TARGET_BLEND_DESC& blend = state->blend.RenderTarget[state->blend.IndependentBlendEnable ? target : 0];
   return blend.BlendEnable || blend.LogicOpEnable || blend.RenderTargetWriteMask != D3D12_COLOR_WRITE_ENABLE_ALL;
}

// Into the scaled mirror of a bound render target, what it holds at the game's size
bool ScaleTargetContent(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, const Upgrade::TextureInfo& info)
{
   const ResourceMirrorState* unscaled = FindMirrorState<OwnedResource>(resource);
   // The other mips aren't in the render target state
   if (info.levels != 1 || (!unscaled && !info.shader_resource) ||
      !Draw::D3D12::Scale(command_list, FindScaledMirrorState<OwnedResource>(resource)->mirror.Get(), unscaled ? unscaled->mirror.Get() : resource,
         {.destination_state = D3D12_RESOURCE_STATE_RENDER_TARGET, .source_state = D3D12_RESOURCE_STATE_RENDER_TARGET}))
      return false;
   Scaling::CountScaledBlit();
   return true;
}

bool HasLiveTarget(const ListState& state)
{
   const auto targets = std::span(state.game_render_targets).first(state.game_render_target_count);
   return Scaling::IsAnyActive() && std::ranges::any_of(targets, [](D3D12_CPU_DESCRIPTOR_HANDLE target) {
      const std::shared_ptr<Slot> slot = Internal::FindSlot(target.ptr);
      return slot && slot->content;
   });
}

void BeginWindow(ID3D12Device* device, const Upgrade::FrameState& frame_state)
{
   if (Scaling::IsActiveOnCurrentThread(device))
      return;
   Scaling::SetTargetResolution(device, frame_state.output);
   Scaling::Begin(device);
}

// Mirrors that don't exist yet are made at the next present (safe across parallel command lists): the targets stay as they are until then.
// True: some target has or gets a mirror.
bool ChainRenderTargets(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, const ListState& state, const Shaders::Database::D3D12::Pipeline* pipeline,
   const ChainPlan& chain)
{
   struct Target
   {
      ID3D12Resource* resource = nullptr;
      Upgrade::TextureInfo info;
      std::optional<Upgrade::TextureInfo> mirror; // To write in, none as it's bound now
      Math::uint2 size = {};
      bool live = false;
      bool scaled = false;
   };

   std::array<Target, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> targets = {};
   const UINT count = state.game_render_target_count;
   Math::uint2 scaled_size = {};
   bool any_unknown = false;
   bool any_planned = false;
   for (UINT i = 0; i < count; i++)
   {
      if (!state.game_render_targets[i].ptr)
         continue;
      ID3D12Resource* resource = ResolveOriginalResource(state.game_render_targets[i].ptr);
      if (!resource)
      {
         any_unknown = true;
         continue;
      }
      Target& target = targets[i];
      target = {.resource = resource, .info = Internal::Describe(resource)};
      target.size = {target.info.width, target.info.height};
      if (FindInPlace(resource))
         continue;
      const ResourceMirrorState* existing = FindMirrorState<OwnedResource>(resource);
      if (existing)
         target.size = {existing->info.width, existing->info.height};
      if (const ResourceScaledMirrorState* live = FindLiveScaledMirrorState<OwnedResource>(resource))
      {
         target.mirror = live->info;
         target.live = target.scaled = true;
      }
      else if (chain.source || std::ranges::contains(chain.seed->rtv_slots, uint8_t(i)))
      {
         target.mirror = PlanMirror(target.info, GetInfo(existing), GetInfo(chain.source), chain.can_scale, chain.frame_state);
         target.scaled = target.mirror && (target.mirror->width != target.info.width || target.mirror->height != target.info.height);
         any_planned |= target.mirror.has_value();
      }
      if (target.mirror)
         target.size = {target.mirror->width, target.mirror->height};
      if (target.scaled && scaled_size.x == 0)
         scaled_size = target.size;
   }

   // Render targets bound together have the same size: the others are scaled too, in their own format, or none is
   bool scaled = scaled_size.x != 0 && !any_unknown;
   for (UINT i = 0; i < count && scaled; i++)
   {
      Target& target = targets[i];
      if (!target.resource || target.size == scaled_size)
         continue;
      const Upgrade::TextureInfo& info = target.info;
      if (chain.can_scale && !target.scaled && info.gpu_only && info.depth_or_layers == 1 && !info.cube && info.samples == 1 && !FindInPlace(target.resource) &&
         ShouldScaleToOutput(info, chain.frame_state))
      {
         const ResourceMirrorState* existing = FindMirrorState<OwnedResource>(target.resource);
         target.mirror = ScaleToOutput(existing ? existing->info : target.mirror.value_or(info), chain.frame_state);
         target.size = {target.mirror->width, target.mirror->height};
         target.scaled = true;
      }
      scaled = target.size == scaled_size;
   }
   bool ready = scaled;
   for (UINT i = 0; i < count; i++)
   {
      Target& target = targets[i];
      if (!target.mirror || target.live)
         continue;
      if (scaled && target.scaled)
      {
         if (HasScaledMirror<OwnedResource>(target.resource, *target.mirror))
            continue;
         ready = false;
      }
      else
      {
         // At the game's size, when it isn't there already
         target.mirror->width = target.info.width;
         target.mirror->height = target.info.height;
         if (target.mirror->format == target.info.format || FindMirrorState<OwnedResource>(target.resource))
            continue;
      }
      Internal::QueueChainMirror(device, target.resource, target.info, *target.mirror, chain.origin);
   }
   for (UINT i = 0; i < count && ready; i++)
   {
      const Target& target = targets[i];
      if (target.scaled && !target.live && KeepsTargetContent(pipeline, i))
         ready = ScaleTargetContent(command_list, target.resource, target.info);
   }
   if (!ready)
      return any_planned;
   BeginWindow(device, chain.frame_state);
   bool has_views = true;
   for (UINT i = 0; i < count; i++)
   {
      if (!targets[i].scaled || targets[i].live)
         continue;
      FindScaledMirrorState<OwnedResource>(targets[i].resource)->content->MarkWritten();
      const std::shared_ptr<Slot> slot = Internal::FindSlot(state.game_render_targets[i].ptr);
      has_views &= slot && slot->content;
   }
   for (UINT i = 0; i < count && !has_views; i++)
   {
      if (targets[i].scaled && !targets[i].live)
         FindScaledMirrorState<OwnedResource>(targets[i].resource)->content->Invalidate();
   }
   return any_planned;
}

// The same for the unordered access views of a dispatch
bool ChainUnorderedAccess(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, const ChainPlan& chain)
{
   std::vector<ID3D12Resource*> written;
   bool any = false;
   Database::D3D12::ForEachBoundTexture(command_list, ShaderStage::Compute, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, [&](UINT slot, ID3D12Resource* resource) {
      if ((chain.seed && !std::ranges::contains(chain.seed->uav_slots, uint8_t(slot))) || FindInPlace(resource) || FindLiveScaledMirrorState<OwnedResource>(resource))
         return;
      const Upgrade::TextureInfo info = Internal::Describe(resource);
      const std::optional<Upgrade::TextureInfo> mirror =
         PlanMirror(info, GetInfo(FindMirrorState<OwnedResource>(resource)), GetInfo(chain.source), chain.can_scale, chain.frame_state);
      const bool scaled = mirror && (mirror->width != info.width || mirror->height != info.height);
      if (!mirror || (!scaled && mirror->format == info.format))
         return;
      any = true;
      if (!scaled || !HasScaledMirror<OwnedResource>(resource, *mirror))
         Internal::QueueChainMirror(device, resource, info, *mirror, chain.origin);
      else if (!std::ranges::contains(written, resource))
         written.push_back(resource);
   });
   if (written.empty())
      return any;
   BeginWindow(device, chain.frame_state);
   for (ID3D12Resource* resource : written)
      FindScaledMirrorState<OwnedResource>(resource)->content->MarkWritten();
   if (!Database::D3D12::SwapUnorderedAccessTables(command_list, Scaling::GetActiveWindow(device), written))
   {
      for (ID3D12Resource* resource : written)
         FindScaledMirrorState<OwnedResource>(resource)->content->Invalidate();
   }
   return any;
}
} // namespace

ID3D12Resource* SeedScaledTarget(ID3D12Device* device, ID3D12Resource* target, uint32_t shader_hash)
{
   if (!device || !target || !IsSwapping() || Chains::GetMode() == Chains::Mode::None ||
      Scaling::GetOptions().mode != Scaling::Mode::ResourcesAndViewports || !Scaling::IsEnabled() || Scaling::CheckCrossThreadOverlap(device))
      return nullptr;
   if (ID3D12Resource* original = FindOriginal(target))
      target = original;
   if (FindInPlace(target) || target->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
      return nullptr;
   const Upgrade::TextureInfo info = Internal::Describe(target);
   const Upgrade::FrameState frame_state = Internal::GetFrameState(device);
   const ResourceMirrorState* existing = FindMirrorState<OwnedResource>(target);
   if ((existing && existing->is_scaled) || !ShouldScaleToOutput(info, frame_state))
      return nullptr;
   const Upgrade::TextureInfo scaled = ScaleToOutput(existing ? existing->info : info, frame_state);
   if (!HasScaledMirror<OwnedResource>(target, scaled))
   {
      Internal::QueueChainMirror(device, target, info, scaled, {Chains::OriginKind::Seed, shader_hash});
      return nullptr;
   }
   BeginWindow(device, frame_state);
   Chains::OnSeedTriggered(Chains::Mode::DirectAndIndirect);
   const ResourceScaledMirrorState* mirror = FindScaledMirrorState<OwnedResource>(target);
   mirror->content->MarkWritten();
   return mirror->mirror.Get();
}

namespace D3D12 {
namespace Internal {

void TryPropagateDirectChain(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, ID3D12Resource* source)
{
   if (Chains::GetMode() < Chains::Mode::Direct || !destination || !source || FindInPlace(destination) || FindLiveScaledMirrorState<OwnedResource>(destination))
      return;
   const ResourceMirrorState* source_mirror = FindActiveMirrorState<OwnedResource>(source);
   if (!source_mirror || destination->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
      return;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return;
   const Upgrade::TextureInfo info = Describe(destination);
   const Upgrade::FrameState frame_state = GetFrameState(device.Get());
   const bool can_scale = Scaling::IsEnabled() && Scaling::GetOptions().mode == Scaling::Mode::ResourcesAndViewports &&
      Scaling::IsActiveOnCurrentThread(device.Get()) && IsOutputSized(*source_mirror, frame_state);
   const std::optional<Upgrade::TextureInfo> mirror = PlanMirror(info, GetInfo(FindMirrorState<OwnedResource>(destination)), GetInfo(source_mirror), can_scale, frame_state);
   if (!mirror)
      return;
   const bool scaled = mirror->width != info.width || mirror->height != info.height;
   if (scaled && HasScaledMirror<OwnedResource>(destination, *mirror))
      FindScaledMirrorState<OwnedResource>(destination)->content->MarkWritten();
   else if (scaled || mirror->format != info.format)
      QueueChainMirror(device.Get(), destination, info, *mirror, {.kind = Chains::OriginKind::DirectChain});
}
} // namespace Internal
} // namespace D3D12

std::optional<D3D12::ListScalingSnapshot> D3D12::GetListScalingSnapshot(ID3D12GraphicsCommandList* command_list)
{
   if (const ListState* state = Hooks::Lifetime::GetState<ListState>(command_list))
      return state->scaling;
   return std::nullopt;
}

Math::float2 D3D12::GetPositionScale(ID3D12GraphicsCommandList* command_list)
{
   const ListState* state = Scaling::IsNeeded() ? Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list) : nullptr;
   if (!state || !state->scaling.viewports_scaled)
      return NO_SCALE;
   return {1.f / state->scaling.viewport_scale.x, 1.f / state->scaling.viewport_scale.y};
}

std::span<const D3D12_RESOURCE_BARRIER> D3D12::AddMirrorBarriers(ID3D12GraphicsCommandList* command_list, std::span<const D3D12_RESOURCE_BARRIER> barriers)
{
   if (Chains::IsNeeded() && command_list)
   {
      if (ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list))
      {
         for (const D3D12_RESOURCE_BARRIER& barrier : barriers)
         {
            if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barrier.Transition.pResource && barrier.Flags != D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)
               state->recorded_barriers.push_back({barrier.Transition.pResource, barrier.Transition.StateAfter});
         }
      }
   }
   if (!HasAnyMirrors())
      return barriers;
   thread_local std::vector<D3D12_RESOURCE_BARRIER> extended;
   extended.clear();
   for (const D3D12_RESOURCE_BARRIER& barrier : barriers)
   {
      ID3D12Resource* resource = barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? barrier.Transition.pResource
         : barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV                              ? barrier.UAV.pResource
                                                                                        : nullptr;
      // Whether or not the scaled one's content is live
      for (const ResourceMirrorState* state : {FindMirrorState<OwnedResource>(resource), static_cast<const ResourceMirrorState*>(FindScaledMirrorState<OwnedResource>(resource))})
      {
         if (!state)
            continue;
         D3D12_RESOURCE_BARRIER mirrored = barrier;
         (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV ? mirrored.UAV.pResource : mirrored.Transition.pResource) = state->mirror.Get();
         extended.push_back(mirrored);
      }
      if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING && (FindMirror(barrier.Aliasing.pResourceBefore) || FindMirror(barrier.Aliasing.pResourceAfter)))
         Internal::aliasing_barriers++;
   }
   if (extended.empty())
      return barriers;
   extended.insert(extended.begin(), barriers.begin(), barriers.end());
   return extended;
}

void D3D12::CommitExecutedBarriers(UINT count, ID3D12CommandList* const* command_lists)
{
   if (!Chains::IsNeeded() || !command_lists)
      return;
   for (UINT i = 0; i < count; i++)
   {
      if (!command_lists[i])
         continue;
      const ListState* state = Hooks::Lifetime::GetState<ListState>(command_lists[i]);
      if (!state || state->recorded_barriers.empty())
         continue;
      for (const BarrierTransition& transition : state->recorded_barriers)
      {
         if (TrackedResourceState* tracked = Hooks::Lifetime::GetState<TrackedResourceState>(transition.resource))
            tracked->committed_state.store(uint32_t(transition.after), std::memory_order_release);
      }
   }
}

void D3D12::ForgetListState(ID3D12GraphicsCommandList* command_list)
{
   if (ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list))
      *state = {};
}

Shaders::Database::D3D12::TargetFormats D3D12::BindRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE*& render_targets, BOOL& single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE*& depth_stencil, bool swapping)
{
   Shaders::Database::D3D12::TargetFormats formats;
   if (swapping)
      SwapRenderTargets(command_list, count, render_targets, single_range, depth_stencil, formats);
   // In-place targets aren't swapped: their formats, and their scale, whether Luma swaps or not
   BindInPlaceTargets(command_list, count, render_targets, single_range, depth_stencil, formats);
   return formats;
}

void BindViewports(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_VIEWPORT*& viewports)
{
   const D3D12_VIEWPORT* game_viewports = viewports;
   RecordViewports(command_list, count, viewports);
   if (viewports == game_viewports)
      ScaleInPlaceViewports(command_list, count, viewports);
}

void BindScissorRects(ID3D12GraphicsCommandList* command_list, UINT& count, const D3D12_RECT*& rects)
{
   const D3D12_RECT* game_rects = rects;
   RecordScissorRects(command_list, count, rects);
   if (rects == game_rects)
      ScaleInPlaceScissors(command_list, count, rects);
}

void PrepareDrawOrDispatch(ID3D12GraphicsCommandList* command_list, bool is_dispatch)
{
   if (!IsSwapping())
      return;
   const bool chains_active = Chains::IsNeeded();
   const bool scaling_active = Scaling::IsNeeded() && Scaling::IsEnabled();
   if (!chains_active && !scaling_active)
      return;
   ListState* state = Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
   if (!state)
      return;
   state->scaling.chain_seed = false;
   state->scaling.chain_propagated = false;
   state->scaling.cross_thread_overlap = false;

   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return;

   uint32_t shader_hash = 0;
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   if (bound.tracked)
   {
      const ShaderStage stage = is_dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
      if (bound.tracked->shaders[size_t(stage)])
         shader_hash = bound.tracked->shaders[size_t(stage)]->hash;
   }

   if (scaling_active && shader_hash != 0 && Scaling::ShouldDeactivateAt(shader_hash))
      Scaling::End(device.Get());

   if (scaling_active && Scaling::CheckCrossThreadOverlap(device.Get()))
      state->scaling.cross_thread_overlap = true;

   const std::optional<Chains::Seed> seed = chains_active && shader_hash != 0 ? Chains::FindSeed(shader_hash) : std::nullopt;
   if (seed && seed->mode != Chains::Mode::None)
      Chains::OnSeedTriggered(seed->mode);
   const bool indirect = chains_active && !seed && Chains::IsIndirectActive();

   if (is_dispatch)
      Database::D3D12::SwapUnorderedAccessTables(command_list, Scaling::GetActiveWindow(device.Get()), {});

   const bool window_active = scaling_active && Scaling::GetActiveWindow(device.Get()) != 0;
   if (const ResourceMirrorState* source = indirect || (seed && window_active) ? FindChainSource(command_list, is_dispatch) : nullptr; seed || source)
   {
      const Upgrade::FrameState frame_state = Internal::GetFrameState(device.Get());
      // A seed always scales what it draws from a scaled mirror
      const bool can_scale = scaling_active && Scaling::GetOptions().mode == Scaling::Mode::ResourcesAndViewports &&
         ((seed && seed->scale && !state->scaling.cross_thread_overlap) || (window_active && source && IsOutputSized(*source, frame_state)));
      const ChainPlan chain = {seed, seed ? nullptr : source, {seed ? Chains::OriginKind::Seed : Chains::OriginKind::IndirectChain, shader_hash}, frame_state, can_scale};
      const bool chained = is_dispatch ? ChainUnorderedAccess(command_list, device.Get(), chain) : ChainRenderTargets(command_list, device.Get(), *state, bound.tracked, chain);
      state->scaling.chain_seed = seed && chained;
      state->scaling.chain_propagated = !seed && chained;
   }

   if (!is_dispatch)
   {
      // The game doesn't always bind its targets again when the scaling window begins or ends
      const uint64_t window = Scaling::GetActiveWindow(device.Get());
      if ((state->target_windowed && state->target_window != window) || (!state->target_windowed && HasLiveTarget(*state)))
         SwapBoundTargets(command_list, *state);
   }

   // If viewports/scissors were bound BEFORE OMSetRenderTargets (or before Scaling::Begin), apply scaling right before draw
   if (is_dispatch || !scaling_active)
      return;
   if (Scaling::GetOptions().mode == Scaling::Mode::ViewportsOnly && Scaling::IsActiveOnCurrentThread(device.Get()))
   {
      const Math::uint2 target = Scaling::GetTargetResolution(device.Get());
      if (target.x > 0 && target.y > 0 && (state->rtv0_size.x == 0 || (state->rtv0_size.x == target.x && state->rtv0_size.y == target.y)))
      {
         Hooks::Scope::Guard scope;
         if (Scaling::GetOptions().scale_viewports && !state->scaling.viewports_scaled && state->scaling.game_viewport_count > 0)
         {
            const D3D12_VIEWPORT full = {0.f, 0.f, float(target.x), float(target.y), 0.f, 1.f};
            command_list->RSSetViewports(1, &full);
            Draw::D3D12::RecordViewports(command_list, 1, &full);
            const D3D12_VIEWPORT& game = state->scaling.game_viewports[0];
            state->scaling.viewports_scaled = true;
            state->scaling.viewport_scale = {full.Width / std::max(game.Width, 1.f), full.Height / std::max(game.Height, 1.f)};
            Scaling::CountViewportRescale();
         }
         if (Scaling::GetOptions().scale_scissors && !state->scaling.scissors_scaled && state->scaling.game_scissor_count > 0)
         {
            const D3D12_RECT full = {0, 0, LONG(target.x), LONG(target.y)};
            command_list->RSSetScissorRects(1, &full);
            Draw::D3D12::RecordScissorRects(command_list, 1, &full);
            state->scaling.scissors_scaled = true;
            Scaling::CountScissorRescale();
         }
      }
   }
   else
   {
      ApplyTargetScale(command_list, *state);
   }
}

void FinishDrawOrDispatch(ID3D12GraphicsCommandList* command_list, bool is_dispatch)
{
   if (!Scaling::IsNeeded() || !Scaling::IsEnabled())
      return;
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   if (bound.tracked)
   {
      const ShaderStage stage = is_dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
      if (bound.tracked->shaders[size_t(stage)] && Scaling::ShouldActivateAfter(bound.tracked->shaders[size_t(stage)]->hash))
      {
         ComPtr<ID3D12Device> device;
         if (SUCCEEDED(command_list->GetDevice(IID_PPV_ARGS(&device))))
            Scaling::Begin(device.Get());
         return;
      }
   }
}
} // namespace Mirrors

std::optional<D3D12_VIEWPORT> Scaling::GetViewport(ID3D12GraphicsCommandList* command_list, UINT index)
{
   const std::optional<Mirrors::D3D12::ListScalingSnapshot> snapshot = Mirrors::D3D12::GetListScalingSnapshot(command_list);
   if (!snapshot || index >= snapshot->game_viewport_count)
      return std::nullopt;
   return snapshot->game_viewports[index];
}
} // namespace Resources
} // namespace Luma
