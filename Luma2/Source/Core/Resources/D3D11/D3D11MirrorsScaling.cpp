#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11MirrorsInternal.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <utility>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Mirrors {
namespace {

using namespace D3D11;
using Internal::ContextChainState;
using Internal::OwnedResource;
using Internal::ResourceMirrorState;
using Internal::ResourceScaledMirrorState;

constexpr Math::float2 NO_SCALE = {1.f, 1.f};

struct BoundTargets
{
   UINT count = 0;
   std::array<ComPtr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> bound;
   // The game's
   std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views = {};
   ComPtr<ID3D11DepthStencilView> depth_stencil;
};

struct ChainPlan
{
   const std::optional<Chains::Seed>& seed;
   const ResourceMirrorState* source = nullptr;
   Chains::Origin origin = {};
   Upgrade::FrameState frame_state = {};
   bool can_scale = false;
};

void ApplyViewportsOnlyExpansion(ID3D11DeviceContext* context, ContextChainState& state, ID3D11Device* device)
{
   if (Scaling::GetOptions().mode != Scaling::Mode::ViewportsOnly || !Scaling::IsEnabled() || !Scaling::IsActiveOnCurrentThread(device))
      return;
   const Math::uint2 target = Scaling::GetTargetResolution(device);
   if (target.x == 0 || target.y == 0)
      return;
   ComPtr<ID3D11RenderTargetView> rtv0;
   context->OMGetRenderTargets(1, &rtv0, nullptr);
   if (!rtv0)
      return;
   ComPtr<ID3D11Resource> res;
   rtv0->GetResource(&res);
   ComPtr<ID3D11Texture2D> tex;
   if (!res || FAILED(res->QueryInterface(IID_PPV_ARGS(&tex))))
      return;
   D3D11_TEXTURE2D_DESC desc;
   tex->GetDesc(&desc);
   if (desc.Width != target.x || desc.Height != target.y)
      return;

   if (Scaling::GetOptions().scale_viewports && !state.scaling.viewports_scaled)
   {
      UINT count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
      D3D11_VIEWPORT current[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
      context->RSGetViewports(&count, current);
      if (count > 0)
      {
         const D3D11_VIEWPORT full = {0.f, 0.f, float(target.x), float(target.y), 0.f, 1.f};
         const bool already_full = count == 1 && current[0].TopLeftX == full.TopLeftX && current[0].TopLeftY == full.TopLeftY && current[0].Width == full.Width &&
            current[0].Height == full.Height && current[0].MinDepth == full.MinDepth && current[0].MaxDepth == full.MaxDepth;
         if (!already_full)
         {
            state.scaling.game_viewport_count = count;
            std::copy_n(current, count, state.scaling.game_viewports.begin());
            context->RSSetViewports(1, &full);
            state.scaling.viewports_scaled = true;
            state.scaling.viewport_scale = {full.Width / std::max(current[0].Width, 1.f), full.Height / std::max(current[0].Height, 1.f)};
            Scaling::CountViewportRescale();
         }
      }
   }
   if (Scaling::GetOptions().scale_scissors && !state.scaling.scissors_scaled)
   {
      UINT count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
      D3D11_RECT current[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
      context->RSGetScissorRects(&count, current);
      if (count > 0)
      {
         const D3D11_RECT full = {0, 0, LONG(target.x), LONG(target.y)};
         const bool already_full =
            count == 1 && current[0].left == full.left && current[0].top == full.top && current[0].right == full.right && current[0].bottom == full.bottom;
         if (!already_full)
         {
            state.scaling.game_scissor_count = count;
            std::copy_n(current, count, state.scaling.game_scissors.begin());
            context->RSSetScissorRects(1, &full);
            state.scaling.scissors_scaled = true;
            Scaling::CountScissorRescale();
         }
      }
   }
}

// The game's viewports and scissors at the scale of the bound targets, or as they were once those aren't scaled
void ApplyTargetScale(ID3D11DeviceContext* context, ContextChainState& state)
{
   ContextScalingSnapshot& scaling = state.scaling;
   const Math::float2 scale = state.target_scale;
   const bool scaled = scale != NO_SCALE;
   if (Scaling::GetOptions().scale_viewports && (scaling.viewports_scaled ? scaling.viewport_scale : NO_SCALE) != scale)
   {
      if (!scaling.viewports_scaled)
      {
         scaling.game_viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
         context->RSGetViewports(&scaling.game_viewport_count, scaling.game_viewports.data());
      }
      std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports = scaling.game_viewports;
      for (UINT i = 0; scaled && i < scaling.game_viewport_count; i++)
      {
         const D3D11_VIEWPORT& game = scaling.game_viewports[i];
         const Scaling::Viewport rescaled = Scaling::RescaleViewport({game.TopLeftX, game.TopLeftY, game.Width, game.Height, game.MinDepth, game.MaxDepth}, scale);
         viewports[i] = {rescaled.x, rescaled.y, rescaled.width, rescaled.height, rescaled.min_depth, rescaled.max_depth};
      }
      if (scaling.game_viewport_count > 0)
      {
         context->RSSetViewports(scaling.game_viewport_count, viewports.data());
         scaling.viewports_scaled = scaled;
         scaling.viewport_scale = scale;
         Scaling::CountViewportRescale();
      }
   }
   if (Scaling::GetOptions().scale_scissors && (scaling.scissors_scaled ? scaling.scissor_scale : NO_SCALE) != scale)
   {
      if (!scaling.scissors_scaled)
      {
         scaling.game_scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
         context->RSGetScissorRects(&scaling.game_scissor_count, scaling.game_scissors.data());
      }
      std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> rects = scaling.game_scissors;
      for (UINT i = 0; scaled && i < scaling.game_scissor_count; i++)
      {
         const D3D11_RECT& game = scaling.game_scissors[i];
         const Scaling::Rect rescaled = Scaling::RescaleRect({game.left, game.top, game.right, game.bottom}, scale);
         rects[i] = {rescaled.left, rescaled.top, rescaled.right, rescaled.bottom};
      }
      if (scaling.game_scissor_count > 0)
      {
         context->RSSetScissorRects(scaling.game_scissor_count, rects.data());
         scaling.scissors_scaled = scaled;
         scaling.scissor_scale = scale;
         Scaling::CountScissorRescale();
      }
   }
}

// Draws into an in-place texture of another size than the game's: the game's viewports and scissors scaled while one is the bound target,
// and the game's again once none is. The game's are read back when Luma first scales them; the game binding new ones makes them its own.
struct InPlaceDrawScaling
{
   static constexpr UINT MAX = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
   Math::float2 viewport_scale = {1.f, 1.f};
   UINT viewport_count = 0;
   std::array<D3D11_VIEWPORT, MAX> game_viewports = {};
   std::array<D3D11_VIEWPORT, MAX> scaled_viewports = {};
   Math::float2 scissor_scale = {1.f, 1.f};
   UINT scissor_count = 0;
   std::array<D3D11_RECT, MAX> game_scissors = {};
   std::array<D3D11_RECT, MAX> scaled_scissors = {};
};

Math::float2 GetBoundInPlaceScale(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11RenderTargetView> targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
   ComPtr<ID3D11DepthStencilView> depth;
   context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets[0].GetAddressOf(), &depth);
   const auto scale_of = [](ID3D11View* view) -> std::optional<Math::float2> {
      if (!view)
         return std::nullopt;
      ComPtr<ID3D11Resource> resource;
      view->GetResource(&resource);
      const InPlaceState* state = FindInPlace(resource.Get());
      return state && state->resized ? std::optional(GetInPlaceScale(state)) : std::nullopt;
   };
   for (const ComPtr<ID3D11RenderTargetView>& target : targets)
   {
      if (const std::optional<Math::float2> scale = scale_of(target.Get()))
         return *scale;
   }
   return scale_of(depth.Get()).value_or(NO_SCALE);
}

void RescaleInPlaceDraw(ID3D11DeviceContext* context)
{
   InPlaceDrawScaling* state = Hooks::Lifetime::GetOrCreateStateCached<InPlaceDrawScaling>(context);
   if (!state)
      return;
   const Math::float2 scale = GetBoundInPlaceScale(context);
   if (scale != state->viewport_scale)
   {
      if (state->viewport_scale == NO_SCALE)
      {
         state->viewport_count = InPlaceDrawScaling::MAX;
         context->RSGetViewports(&state->viewport_count, state->game_viewports.data());
      }
      for (UINT i = 0; i < state->viewport_count; i++)
      {
         const D3D11_VIEWPORT& game = state->game_viewports[i];
         const Scaling::Viewport scaled = Scaling::RescaleViewport({game.TopLeftX, game.TopLeftY, game.Width, game.Height, game.MinDepth, game.MaxDepth}, scale);
         state->scaled_viewports[i] = {scaled.x, scaled.y, scaled.width, scaled.height, scaled.min_depth, scaled.max_depth};
      }
      if (state->viewport_count > 0)
      {
         context->RSSetViewports(state->viewport_count, scale == NO_SCALE ? state->game_viewports.data() : state->scaled_viewports.data());
         Scaling::CountViewportRescale();
      }
      state->viewport_scale = scale;
   }
   if (scale != state->scissor_scale)
   {
      if (state->scissor_scale == NO_SCALE)
      {
         state->scissor_count = InPlaceDrawScaling::MAX;
         context->RSGetScissorRects(&state->scissor_count, state->game_scissors.data());
      }
      for (UINT i = 0; i < state->scissor_count; i++)
      {
         const D3D11_RECT& game = state->game_scissors[i];
         const Scaling::Rect scaled = Scaling::RescaleRect({game.left, game.top, game.right, game.bottom}, scale);
         state->scaled_scissors[i] = {scaled.left, scaled.top, scaled.right, scaled.bottom};
      }
      if (state->scissor_count > 0)
      {
         context->RSSetScissorRects(state->scissor_count, scale == NO_SCALE ? state->game_scissors.data() : state->scaled_scissors.data());
         Scaling::CountScissorRescale();
      }
      state->scissor_scale = scale;
   }
}

// The game's bind replaces what Luma scaled, unless it binds back what Luma had set (a save and restore around its own work)
void OnGameViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports)
{
   InPlaceDrawScaling* state = Hooks::Lifetime::GetOrCreateStateCached<InPlaceDrawScaling>(context);
   if (!state || state->viewport_scale == NO_SCALE)
      return;
   if (viewports && count == state->viewport_count && std::memcmp(viewports, state->scaled_viewports.data(), sizeof(D3D11_VIEWPORT) * count) == 0)
      return;
   state->viewport_scale = NO_SCALE;
}

void OnGameScissors(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects)
{
   InPlaceDrawScaling* state = Hooks::Lifetime::GetOrCreateStateCached<InPlaceDrawScaling>(context);
   if (!state || state->scissor_scale == NO_SCALE)
      return;
   if (rects && count == state->scissor_count && std::memcmp(rects, state->scaled_scissors.data(), sizeof(D3D11_RECT) * count) == 0)
      return;
   state->scissor_scale = NO_SCALE;
}

const Upgrade::TextureInfo* GetInfo(const ResourceMirrorState* mirror)
{
   return mirror ? &mirror->info : nullptr;
}

bool IsOutputSized(const ResourceMirrorState& mirror, const Upgrade::FrameState& frame_state)
{
   return mirror.is_scaled || (mirror.info.width == frame_state.output.x && mirror.info.height == frame_state.output.y);
}

// The output merger's UAVs are kept
void BindTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth_stencil)
{
   context->OMSetRenderTargetsAndUnorderedAccessViews(count, views, depth_stencil, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
}

BoundTargets GetBoundTargets(ID3D11DeviceContext* context, const ContextChainState& state)
{
   BoundTargets targets;
   context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets.bound[0].GetAddressOf(), &targets.depth_stencil);
   for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
   {
      if (!targets.bound[i])
         continue;
      targets.count = i + 1;
      ID3D11RenderTargetView* original = FindOriginalView(targets.bound[i].Get());
      targets.views[i] = original ? original : targets.bound[i].Get();
   }
   if (state.detached_depth)
      targets.depth_stencil = state.detached_depth;
   if (ID3D11DepthStencilView* original = FindOriginalView(targets.depth_stencil.Get()))
      targets.depth_stencil = original;
   return targets;
}

// As if the game bound its targets now
void SwapBoundTargets(ID3D11DeviceContext* context, const BoundTargets& targets)
{
   std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views = targets.views;
   ID3D11DepthStencilView* depth_stencil = targets.depth_stencil.Get();
   SwapTargets(context, targets.count, views.data(), depth_stencil);
   if (!std::ranges::equal(views, targets.bound, {}, {}, &ComPtr<ID3D11RenderTargetView>::Get))
      BindTargets(context, targets.count, views.data(), depth_stencil);
}

// Whether a draw into the target keeps some of what it held
bool KeepsTargetContent(ID3D11DeviceContext* context, UINT target)
{
   ComPtr<ID3D11BlendState> state;
   context->OMGetBlendState(&state, nullptr, nullptr);
   if (!state)
      return false;
   D3D11_BLEND_DESC desc;
   state->GetDesc(&desc);
   const D3D11_RENDER_TARGET_BLEND_DESC& blend = desc.RenderTarget[desc.IndependentBlendEnable ? target : 0];
   return blend.BlendEnable || blend.RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL;
}

void BeginWindow(ID3D11Device* device, const Upgrade::FrameState& frame_state)
{
   if (Scaling::IsActiveOnCurrentThread(device))
      return;
   Scaling::SetTargetResolution(device, frame_state.output);
   Scaling::Begin(device);
}

// The best mirror among those the shader reads
const ResourceMirrorState* FindChainSource(ID3D11DeviceContext* context, const ContextChainState& state, bool is_dispatch)
{
   const auto priority = [](const ResourceMirrorState& mirror) {
      return (Utils::Format::DXGI::IsRgba(mirror.info.format, true) ? 3 : 1) + (mirror.is_scaled ? 1 : 0);
   };
   const auto& upgraded = is_dispatch ? state.cs_srvs_upgraded : state.ps_srvs_upgraded;
   const ResourceMirrorState* source = nullptr;
   for (UINT i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++)
   {
      if (!upgraded[i])
         continue;
      ComPtr<ID3D11ShaderResourceView> srv;
      if (is_dispatch)
         context->CSGetShaderResources(i, 1, &srv);
      else
         context->PSGetShaderResources(i, 1, &srv);
      if (!srv)
         continue;
      ID3D11Resource* resource = GetViewResource(srv.Get());
      ID3D11Resource* original = FindOriginal(resource);
      const ResourceMirrorState* candidate = FindActiveMirrorState<OwnedResource>(original);
      if (candidate && candidate->mirror.Get() == resource && (!source || priority(*candidate) > priority(*source)))
         source = candidate;
   }
   return source;
}

// True: some target got a mirror
bool ChainRenderTargets(ID3D11DeviceContext* context, ID3D11Device* device, ContextChainState& state, const ChainPlan& chain)
{
   struct Target
   {
      ID3D11Resource* resource = nullptr;
      Upgrade::TextureInfo info;
      std::optional<Upgrade::TextureInfo> mirror; // To write in, none as it's bound now
      Math::uint2 size = {};
      bool live = false;
      bool scaled = false;
   };

   const BoundTargets bound = GetBoundTargets(context, state);
   std::array<Target, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets = {};
   Math::uint2 scaled_size = {};
   bool any_live = false;
   bool any_planned = false;
   for (UINT i = 0; i < bound.count; i++)
   {
      ID3D11Resource* resource = GetViewResource(bound.views[i]);
      const std::optional<Upgrade::TextureInfo> info = Internal::DescribeResource(resource);
      if (!info)
         continue;
      Target& target = targets[i];
      target = {.resource = resource, .info = *info, .size = {info->width, info->height}};
      if (FindInPlace(resource))
         continue;
      const ResourceMirrorState* existing = FindMirrorState<OwnedResource>(resource);
      if (existing)
         target.size = {existing->info.width, existing->info.height};
      if (const ResourceScaledMirrorState* live = FindLiveScaledMirrorState<OwnedResource>(resource))
      {
         target.mirror = live->info;
         target.live = target.scaled = any_live = true;
      }
      else if (chain.source || std::ranges::contains(chain.seed->rtv_slots, uint8_t(i)))
      {
         target.mirror = PlanMirror(*info, GetInfo(existing), GetInfo(chain.source), chain.can_scale, chain.frame_state);
         target.scaled = target.mirror && (target.mirror->width != info->width || target.mirror->height != info->height);
         any_planned |= target.mirror.has_value();
      }
      if (target.mirror)
         target.size = {target.mirror->width, target.mirror->height};
      if (target.scaled && scaled_size.x == 0)
         scaled_size = target.size;
   }
   if (!any_live && !any_planned)
      return false;

   // Render targets bound together have the same size: the others are scaled too, in their own format, or none is
   bool scaled = scaled_size.x != 0;
   for (UINT i = 0; i < bound.count && scaled; i++)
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
   for (UINT i = 0; i < bound.count && scaled; i++)
   {
      const Target& target = targets[i];
      if (target.scaled && !target.live)
         scaled = Internal::RequestChainMirror(context, device, target.resource, target.info, *target.mirror, chain.origin) &&
            Internal::FindScaledMirrorView(bound.views[i]);
   }
   for (UINT i = 0; i < bound.count; i++)
   {
      Target& target = targets[i];
      if (!target.mirror || target.live || (scaled && target.scaled))
         continue;
      // At the game's size, when it isn't there already
      target.mirror->width = target.info.width;
      target.mirror->height = target.info.height;
      if (target.mirror->format != target.info.format)
         Internal::RequestChainMirror(context, device, target.resource, target.info, *target.mirror, chain.origin);
   }
   if (scaled)
   {
      BeginWindow(device, chain.frame_state);
      for (UINT i = 0; i < bound.count; i++)
      {
         const Target& target = targets[i];
         if (!target.scaled || target.live)
            continue;
         const ResourceScaledMirrorState* mirror = FindScaledMirrorState<OwnedResource>(target.resource);
         if (KeepsTargetContent(context, i))
         {
            const ResourceMirrorState* unscaled = FindMirrorState<OwnedResource>(target.resource);
            Internal::ConvertingCopy(context, mirror->mirror.Get(), unscaled ? unscaled->mirror.Get() : target.resource);
         }
         mirror->content->MarkWritten();
      }
   }
   SwapBoundTargets(context, bound);
   return any_planned;
}

void SwapBoundUnorderedAccess(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11UnorderedAccessView> uavs[D3D11_PS_CS_UAV_REGISTER_COUNT];
   context->CSGetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs[0].GetAddressOf());
   for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; i++)
   {
      ID3D11UnorderedAccessView* view = FindOriginalView(uavs[i].Get());
      if (!view)
         continue;
      if (ID3D11UnorderedAccessView* mirror = FindMirrorView(view))
         view = mirror;
      if (view != uavs[i].Get())
         context->CSSetUnorderedAccessViews(i, 1, &view, nullptr);
   }
}

bool ChainUnorderedAccess(ID3D11DeviceContext* context, ID3D11Device* device, const ChainPlan& chain)
{
   ComPtr<ID3D11UnorderedAccessView> uavs[D3D11_PS_CS_UAV_REGISTER_COUNT];
   context->CSGetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs[0].GetAddressOf());
   bool any = false;
   for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; i++)
   {
      if (!uavs[i] || (chain.seed && !std::ranges::contains(chain.seed->uav_slots, uint8_t(i))))
         continue;
      ID3D11UnorderedAccessView* original = FindOriginalView(uavs[i].Get());
      ID3D11UnorderedAccessView* view = original ? original : uavs[i].Get();
      ID3D11Resource* resource = GetViewResource(view);
      const std::optional<Upgrade::TextureInfo> info = Internal::DescribeResource(resource);
      if (!info || FindInPlace(resource) || FindLiveScaledMirrorState<OwnedResource>(resource))
         continue;
      const std::optional<Upgrade::TextureInfo> mirror =
         PlanMirror(*info, GetInfo(FindMirrorState<OwnedResource>(resource)), GetInfo(chain.source), chain.can_scale, chain.frame_state);
      if (!mirror || !Internal::RequestChainMirror(context, device, resource, *info, *mirror, chain.origin))
         continue;
      if (mirror->width != info->width || mirror->height != info->height)
      {
         if (!Internal::FindScaledMirrorView(view))
            continue;
         BeginWindow(device, chain.frame_state);
         FindScaledMirrorState<OwnedResource>(resource)->content->MarkWritten();
      }
      if (ID3D11UnorderedAccessView* mirror_view = FindMirrorView(view))
      {
         context->CSSetUnorderedAccessViews(i, 1, &mirror_view, nullptr);
         any = true;
      }
   }
   return any;
}

} // namespace

ID3D11RenderTargetView* SeedScaledTarget(ID3D11Device* device, ID3D11RenderTargetView* target, uint32_t shader_hash)
{
   if (!device || !target || !IsSwapping() || Chains::GetMode() == Chains::Mode::None ||
      Scaling::GetOptions().mode != Scaling::Mode::ResourcesAndViewports || !Scaling::IsEnabled() || Scaling::CheckCrossThreadOverlap(device))
      return nullptr;
   if (ID3D11RenderTargetView* original = FindOriginalView(target))
      target = original;
   ID3D11Resource* resource = GetViewResource(target);
   const auto info = Internal::DescribeResource(resource);
   const auto frame = Internal::GetFrameState(device);
   const ResourceMirrorState* existing = FindMirrorState<OwnedResource>(resource);
   if (!info || (existing && existing->is_scaled) || !ShouldScaleToOutput(*info, frame))
      return nullptr;
   const Upgrade::TextureInfo scaled = ScaleToOutput(existing ? existing->info : *info, frame);
   if (!Internal::MaterializeChainMirror(device, resource, *info, scaled, {Chains::OriginKind::Seed, shader_hash}))
      return nullptr;
   ID3D11RenderTargetView* view = Internal::FindScaledMirrorView(target);
   if (!view)
      return nullptr;
   BeginWindow(device, frame);
   Chains::OnSeedTriggered(Chains::Mode::DirectAndIndirect);
   FindScaledMirrorState<OwnedResource>(resource)->content->MarkWritten();
   return view;
}

namespace D3D11 {
namespace Internal {

void TryPropagateDirectChain(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source)
{
   if (Chains::GetMode() < Chains::Mode::Direct || !destination || !source || FindLiveScaledMirrorState<OwnedResource>(destination))
      return;
   const ResourceMirrorState* source_mirror = FindActiveMirrorState<OwnedResource>(source);
   const std::optional<Upgrade::TextureInfo> info = source_mirror ? DescribeResource(destination) : std::nullopt;
   if (!info)
      return;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   const Upgrade::FrameState frame_state = GetFrameState(device.Get());
   const bool can_scale = Scaling::IsEnabled() && Scaling::GetOptions().mode == Scaling::Mode::ResourcesAndViewports &&
      Scaling::IsActiveOnCurrentThread(device.Get()) && IsOutputSized(*source_mirror, frame_state);
   const std::optional<Upgrade::TextureInfo> mirror = PlanMirror(*info, GetInfo(FindMirrorState<OwnedResource>(destination)), GetInfo(source_mirror), can_scale, frame_state);
   if (!mirror || !RequestChainMirror(context, device.Get(), destination, *info, *mirror, {.kind = Chains::OriginKind::DirectChain}))
      return;
   if (mirror->width != info->width || mirror->height != info->height)
      FindScaledMirrorState<OwnedResource>(destination)->content->MarkWritten();
}
} // namespace Internal
} // namespace D3D11

void BindViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports)
{
   if (!Scaling::IsNeeded())
      return;
   if (HasAnyResizedInPlace())
      OnGameViewports(context, count, viewports);
   ContextChainState* state = Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context);
   if (!state)
      return;
   state->scaling.viewports_scaled = false;
   state->scaling.game_viewport_count = std::min<UINT>(count, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
   if (viewports && state->scaling.game_viewport_count > 0)
      std::copy_n(viewports, state->scaling.game_viewport_count, state->scaling.game_viewports.begin());
   if (count == 0 || Scaling::GetOptions().mode != Scaling::Mode::ViewportsOnly)
      return;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (Scaling::CheckCrossThreadOverlap(device.Get()))
   {
      state->scaling.cross_thread_overlap = true;
      return;
   }
   ApplyViewportsOnlyExpansion(context, *state, device.Get());
}

void BindScissorRects(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects)
{
   if (!Scaling::IsNeeded())
      return;
   if (HasAnyResizedInPlace())
      OnGameScissors(context, count, rects);
   ContextChainState* state = Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context);
   if (!state)
      return;
   state->scaling.scissors_scaled = false;
   state->scaling.game_scissor_count = std::min<UINT>(count, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
   if (rects && state->scaling.game_scissor_count > 0)
      std::copy_n(rects, state->scaling.game_scissor_count, state->scaling.game_scissors.begin());
   if (count == 0 || Scaling::GetOptions().mode != Scaling::Mode::ViewportsOnly)
      return;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (Scaling::CheckCrossThreadOverlap(device.Get()))
   {
      state->scaling.cross_thread_overlap = true;
      return;
   }
   ApplyViewportsOnlyExpansion(context, *state, device.Get());
}

void PrepareDrawOrDispatch(ID3D11DeviceContext* context, bool is_dispatch)
{
   // In-place textures stay resized: whether Luma swaps or not
   if (!is_dispatch && HasAnyResizedInPlace())
      RescaleInPlaceDraw(context);
   if (!IsSwapping())
      return;
   const bool chains_active = Chains::IsNeeded();
   const bool scaling_active = Scaling::IsNeeded() && Scaling::IsEnabled();
   if (!chains_active && !scaling_active)
      return;

   ContextChainState* state = Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context);
   if (!state)
      return;
   state->scaling.chain_seed = false;
   state->scaling.chain_propagated = false;
   state->scaling.cross_thread_overlap = false;

   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (!device)
      return;

   uint32_t shader_hash = 0;
   if (const Shaders::Variants::D3D11::BoundShaders* bound = Shaders::Variants::D3D11::GetBoundShaders(context))
   {
      const ShaderStage stage = is_dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
      if (bound->shaders[size_t(stage)])
         shader_hash = bound->shaders[size_t(stage)]->hash;
   }

   if (scaling_active && shader_hash != 0 && Scaling::ShouldDeactivateAt(shader_hash))
      Scaling::End(device.Get());

   if (scaling_active && Scaling::CheckCrossThreadOverlap(device.Get()))
      state->scaling.cross_thread_overlap = true;

   const std::optional<Chains::Seed> seed = chains_active && shader_hash != 0 ? Chains::FindSeed(shader_hash) : std::nullopt;
   if (seed && seed->mode != Chains::Mode::None)
      Chains::OnSeedTriggered(seed->mode);
   const bool indirect = chains_active && !seed && Chains::IsIndirectActive() &&
      (is_dispatch ? (state->any_cs_srvs_upgraded || state->any_cs_uavs_upgraded) : (state->any_ps_srvs_upgraded || state->any_ps_uavs_upgraded));

   // The game doesn't always bind again what it writes when the scaling window begins or ends
   const uint64_t window = Scaling::GetActiveWindow(device.Get());
   if (!is_dispatch && state->target_window != window)
      SwapBoundTargets(context, GetBoundTargets(context, *state));
   else if (is_dispatch && std::exchange(state->unordered_access_window, window) != window)
      SwapBoundUnorderedAccess(context);

   const bool window_active = window != 0 && scaling_active;
   if (const ResourceMirrorState* source = indirect || (seed && window_active) ? FindChainSource(context, *state, is_dispatch) : nullptr; seed || source)
   {
      const Upgrade::FrameState frame_state = Internal::GetFrameState(device.Get());
      // A seed always scales what it draws from a scaled mirror
      const bool can_scale = scaling_active && Scaling::GetOptions().mode == Scaling::Mode::ResourcesAndViewports &&
         ((seed && seed->scale && !state->scaling.cross_thread_overlap) || (window_active && source && IsOutputSized(*source, frame_state)));
      const ChainPlan chain = {seed, seed ? nullptr : source, {seed ? Chains::OriginKind::Seed : Chains::OriginKind::IndirectChain, shader_hash}, frame_state, can_scale};
      const bool chained = is_dispatch ? ChainUnorderedAccess(context, device.Get(), chain) : ChainRenderTargets(context, device.Get(), *state, chain);
      state->scaling.chain_seed = seed && chained;
      state->scaling.chain_propagated = !seed && chained;
   }

   if (is_dispatch || !scaling_active)
      return;

   if (Scaling::GetOptions().mode == Scaling::Mode::ViewportsOnly)
   {
      ApplyViewportsOnlyExpansion(context, *state, device.Get());
      return;
   }

   ApplyTargetScale(context, *state);
}

void FinishDrawOrDispatch(ID3D11DeviceContext* context, bool is_dispatch)
{
   if (!Scaling::IsNeeded() || !Scaling::IsEnabled())
      return;
   if (const Shaders::Variants::D3D11::BoundShaders* bound = Shaders::Variants::D3D11::GetBoundShaders(context))
   {
      const ShaderStage stage = is_dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
      if (bound->shaders[size_t(stage)] && Scaling::ShouldActivateAfter(bound->shaders[size_t(stage)]->hash))
      {
         ComPtr<ID3D11Device> device;
         context->GetDevice(&device);
         Scaling::Begin(device.Get());
         return;
      }
   }
}

void D3D11::ForgetContextState(ID3D11DeviceContext* context)
{
   if (ContextChainState* state = Hooks::Lifetime::GetState<ContextChainState>(context))
      *state = {};
   if (InPlaceDrawScaling* state = Hooks::Lifetime::GetState<InPlaceDrawScaling>(context))
      *state = {};
}

std::optional<D3D11::ContextScalingSnapshot> D3D11::GetContextScalingSnapshot(ID3D11DeviceContext* context)
{
   if (const ContextChainState* state = Hooks::Lifetime::GetState<ContextChainState>(context))
      return state->scaling;
   return std::nullopt;
}

Math::float2 D3D11::GetPositionScale(ID3D11DeviceContext* context)
{
   const ContextChainState* state = Scaling::IsNeeded() ? Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context) : nullptr;
   if (!state || !state->scaling.viewports_scaled)
      return NO_SCALE;
   return {1.f / state->scaling.viewport_scale.x, 1.f / state->scaling.viewport_scale.y};
}
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
