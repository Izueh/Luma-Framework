#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11MirrorsInternal.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Hooks/ObjectLifetime.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Utils/Format.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Mirrors {
namespace D3D11 {
namespace {

using Internal::ContextChainState;
using Internal::OwnedResource;
using Internal::ResourceMirrorState;
using Internal::ResourceScaledMirrorState;

struct OriginalViewState
{
   ID3D11View* original = nullptr;
};

struct ViewState
{
   ComPtr<ID3D11View> mirror;
   ID3D11Resource* mirror_resource = nullptr;

   ViewState(ComPtr<ID3D11View>&& view, ID3D11Resource* resource) : mirror(std::move(view)), mirror_resource(resource) { CountView(1); }

   ViewState(const ViewState&) = delete;
   ViewState& operator=(const ViewState&) = delete;

   ~ViewState()
   {
      Hooks::Lifetime::RemoveState<OriginalViewState>(mirror.Get());
      CountView(-1);
   }
};

// Of the scaled mirror, which can be replaced by another
struct ScaledViewState : ViewState
{
   using ViewState::ViewState;
};

struct ResourceViewList
{
   std::mutex mutex; // Never held with another
   ID3D11Resource* resource = nullptr;
   std::vector<ID3D11View*> views;
};

struct ResourceViewListOwner
{
   std::shared_ptr<ResourceViewList> list;

   ~ResourceViewListOwner()
   {
      if (!list)
         return;
      std::scoped_lock lock(list->mutex);
      list->resource = nullptr;
      list->views.clear();
   }
};

struct ViewRegistration
{
   std::shared_ptr<ResourceViewList> list;
   ID3D11View* view = nullptr;

   ~ViewRegistration()
   {
      if (!list || !view)
         return;
      std::scoped_lock lock(list->mutex);
      std::erase(list->views, view);
   }
};

void RegisterViewResource(ID3D11Resource* resource, ID3D11View* view)
{
   if (!resource || !view)
      return;
   ResourceViewListOwner* owner = Hooks::Lifetime::GetOrCreateState<ResourceViewListOwner>(resource, [resource] {
      auto list = std::make_shared<ResourceViewList>();
      list->resource = resource;
      return new ResourceViewListOwner(std::move(list));
   });
   if (!owner || !owner->list)
      return;
   {
      std::scoped_lock lock(owner->list->mutex);
      if (std::ranges::find(owner->list->views, view) == owner->list->views.end())
         owner->list->views.push_back(view);
   }
   Hooks::Lifetime::SetState<ViewRegistration>(view, owner->list, view);
}

template <typename Desc>
Desc ToBaseDesc(const auto& desc1)
{
   Desc desc;
   std::memcpy(&desc, &desc1, sizeof(desc));
   return desc;
}

Upgrade::ViewKind GetViewKind(const D3D11_SHADER_RESOURCE_VIEW_DESC1*) { return Upgrade::ViewKind::ShaderResource; }

Upgrade::ViewKind GetViewKind(const D3D11_SHADER_RESOURCE_VIEW_DESC*) { return Upgrade::ViewKind::ShaderResource; }

Upgrade::ViewKind GetViewKind(const D3D11_RENDER_TARGET_VIEW_DESC1*) { return Upgrade::ViewKind::RenderTarget; }

Upgrade::ViewKind GetViewKind(const D3D11_RENDER_TARGET_VIEW_DESC*) { return Upgrade::ViewKind::RenderTarget; }

Upgrade::ViewKind GetViewKind(const D3D11_UNORDERED_ACCESS_VIEW_DESC1*) { return Upgrade::ViewKind::UnorderedAccess; }

Upgrade::ViewKind GetViewKind(const D3D11_UNORDERED_ACCESS_VIEW_DESC*) { return Upgrade::ViewKind::UnorderedAccess; }

Upgrade::ViewKind GetViewKind(const D3D11_DEPTH_STENCIL_VIEW_DESC*) { return Upgrade::ViewKind::DepthStencil; }

HRESULT CreateView(ID3D11Device* device, ID3D11Resource* mirror, const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc, ComPtr<ID3D11View>& view)
{
   const D3D11_SHADER_RESOURCE_VIEW_DESC base = desc ? ToBaseDesc<D3D11_SHADER_RESOURCE_VIEW_DESC>(*desc) : D3D11_SHADER_RESOURCE_VIEW_DESC{};
   return device->CreateShaderResourceView(mirror, desc ? &base : nullptr, reinterpret_cast<ID3D11ShaderResourceView**>(view.GetAddressOf()));
}

HRESULT CreateView(ID3D11Device* device, ID3D11Resource* mirror, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ComPtr<ID3D11View>& view)
{
   return device->CreateShaderResourceView(mirror, desc, reinterpret_cast<ID3D11ShaderResourceView**>(view.GetAddressOf()));
}

HRESULT CreateView(ID3D11Device* device, ID3D11Resource* mirror, const D3D11_RENDER_TARGET_VIEW_DESC1* desc, ComPtr<ID3D11View>& view)
{
   const D3D11_RENDER_TARGET_VIEW_DESC base = desc ? ToBaseDesc<D3D11_RENDER_TARGET_VIEW_DESC>(*desc) : D3D11_RENDER_TARGET_VIEW_DESC{};
   return device->CreateRenderTargetView(mirror, desc ? &base : nullptr, reinterpret_cast<ID3D11RenderTargetView**>(view.GetAddressOf()));
}

HRESULT CreateView(ID3D11Device* device, ID3D11Resource* mirror, const D3D11_RENDER_TARGET_VIEW_DESC* desc, ComPtr<ID3D11View>& view)
{
   return device->CreateRenderTargetView(mirror, desc, reinterpret_cast<ID3D11RenderTargetView**>(view.GetAddressOf()));
}

HRESULT CreateView(ID3D11Device* device, ID3D11Resource* mirror, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ComPtr<ID3D11View>& view)
{
   const D3D11_UNORDERED_ACCESS_VIEW_DESC base = desc ? ToBaseDesc<D3D11_UNORDERED_ACCESS_VIEW_DESC>(*desc) : D3D11_UNORDERED_ACCESS_VIEW_DESC{};
   return device->CreateUnorderedAccessView(mirror, desc ? &base : nullptr, reinterpret_cast<ID3D11UnorderedAccessView**>(view.GetAddressOf()));
}

HRESULT CreateView(ID3D11Device* device, ID3D11Resource* mirror, const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc, ComPtr<ID3D11View>& view)
{
   return device->CreateUnorderedAccessView(mirror, desc, reinterpret_cast<ID3D11UnorderedAccessView**>(view.GetAddressOf()));
}

HRESULT CreateView(ID3D11Device* device, ID3D11Resource* mirror, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ComPtr<ID3D11View>& view)
{
   return device->CreateDepthStencilView(mirror, desc, reinterpret_cast<ID3D11DepthStencilView**>(view.GetAddressOf()));
}

// The game's view format of a texture upgraded in place, between the Pre and the Post of its view creation (same thread)
thread_local DXGI_FORMAT game_view_format = DXGI_FORMAT_UNKNOWN;

template <typename Desc>
DXGI_FORMAT MapInPlaceViewFormat(ID3D11Resource* resource, std::optional<Desc>& desc)
{
   const InPlaceState* state = FindInPlace(resource);
   if (!state || !desc)
      return DXGI_FORMAT_UNKNOWN;
   const DXGI_FORMAT game_format = desc->Format;
   const DXGI_FORMAT format = Upgrade::GetBestViewFormat(game_format, GetViewKind(&*desc), state->original_info.format, state->info.format);
   if (format == DXGI_FORMAT_UNKNOWN || format == game_format)
      return DXGI_FORMAT_UNKNOWN;
   desc->Format = format;
   return game_format;
}

template <typename State, typename Desc, typename View>
View* CreateMirroredView(ID3D11Device* device, const ResourceMirrorState* state, const Desc* desc, View* view)
{
   if (!state || !view)
      return nullptr;
   std::optional<Desc> mirror_desc;
   if (desc)
   {
      mirror_desc = *desc;
      const DXGI_FORMAT format = Upgrade::GetBestViewFormat(desc->Format, GetViewKind(desc), state->original_info.format, state->info.format);
      mirror_desc->Format = format != DXGI_FORMAT_UNKNOWN ? format : desc->Format;
   }
   ComPtr<ID3D11View> mirror_view;
   const HRESULT result = CreateView(device, state->mirror.Get(), mirror_desc ? &*mirror_desc : nullptr, mirror_view);
   if (FAILED(result) || !mirror_view)
   {
      LogCreationFailure(std::format("a view of a {} mirror", Utils::Format::GetName(state->info.format)), result);
      return nullptr;
   }
   View* raw = static_cast<View*>(mirror_view.Get());
   Hooks::Lifetime::SetState<OriginalViewState>(mirror_view.Get(), static_cast<ID3D11View*>(view));
   RegisterViewResource(state->mirror.Get(), mirror_view.Get());
   return Hooks::Lifetime::SetState<State>(view, std::move(mirror_view), state->mirror.Get()) ? raw : nullptr;
}

template <typename State, typename View>
View* CreateMirrorViewLazily(View* view, const ResourceMirrorState* state)
{
   if (!view || !state)
      return nullptr;
   ComPtr<ID3D11Device> device;
   view->GetDevice(&device);
   if (!device)
      return nullptr;
   if constexpr (std::is_same_v<View, ID3D11ShaderResourceView>)
   {
      D3D11_SHADER_RESOURCE_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView<State>(device.Get(), state, &desc, view);
   }
   else if constexpr (std::is_same_v<View, ID3D11RenderTargetView>)
   {
      D3D11_RENDER_TARGET_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView<State>(device.Get(), state, &desc, view);
   }
   else if constexpr (std::is_same_v<View, ID3D11UnorderedAccessView>)
   {
      D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView<State>(device.Get(), state, &desc, view);
   }
   else if constexpr (std::is_same_v<View, ID3D11DepthStencilView>)
   {
      D3D11_DEPTH_STENCIL_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView<State>(device.Get(), state, &desc, view);
   }
   else
   {
      return nullptr;
   }
}

template <typename View>
View* FindUnscaledMirrorViewImpl(View* view)
{
   if (!view)
      return nullptr;
   if (const ViewState* state = Hooks::Lifetime::GetState<ViewState>(view))
      return static_cast<View*>(state->mirror.Get());
   return Chains::IsNeeded() ? CreateMirrorViewLazily<ViewState>(view, FindMirrorState<OwnedResource>(GetViewResource(view))) : nullptr;
}

template <typename View>
View* FindScaledMirrorViewImpl(View* view, const ResourceScaledMirrorState* mirror)
{
   if (!view || !mirror)
      return nullptr;
   if (const ScaledViewState* state = Hooks::Lifetime::GetState<ScaledViewState>(view); state && state->mirror_resource == mirror->mirror.Get())
      return static_cast<View*>(state->mirror.Get());
   return CreateMirrorViewLazily<ScaledViewState>(view, mirror);
}

template <typename View>
View* FindMirrorViewImpl(View* view)
{
   if (view && Scaling::IsAnyActive() && Scaling::HasScaledMirrors())
   {
      if (View* scaled = FindScaledMirrorViewImpl(view, FindLiveScaledMirrorState<OwnedResource>(GetViewResource(view))))
         return scaled;
   }
   return FindUnscaledMirrorViewImpl(view);
}

bool IsUniform(UINT count, ID3D11RenderTargetView* const* views)
{
   Math::uint2 size = {};
   for (UINT i = 0; i < count; i++)
   {
      const std::optional<Upgrade::TextureInfo> info = Internal::DescribeResource(GetViewResource(views[i]));
      if (!info)
         continue;
      if (size.x != 0 && size != Math::uint2{info->width, info->height})
         return false;
      size = {info->width, info->height};
   }
   return true;
}

template <typename Desc, typename View>
const Desc* UpgradeCreatedView(ID3D11Device* device, ID3D11Resource* resource, const Desc* desc, View* view, Desc& game_desc)
{
   RegisterViewResource(resource, view);
   CreateMirroredView<ViewState>(device, FindMirrorState<OwnedResource>(resource), desc, view);
   const DXGI_FORMAT format = std::exchange(game_view_format, DXGI_FORMAT_UNKNOWN);
   if (!desc || format == DXGI_FORMAT_UNKNOWN)
      return desc;
   game_desc = *desc;
   game_desc.Format = format;
   return &game_desc;
}
} // namespace

void PrepareView(ID3D11Resource* resource, std::optional<D3D11_SHADER_RESOURCE_VIEW_DESC1>& desc)
{
   if (const DXGI_FORMAT format = FindBufferFormat(resource); format != DXGI_FORMAT_UNKNOWN)
   {
      if (!desc)
         desc = CD3D11_SHADER_RESOURCE_VIEW_DESC1(Internal::DescribeResource(resource)->samples > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D, format);
      else if (desc->Format == DXGI_FORMAT_UNKNOWN)
         desc->Format = format;
   }
   game_view_format = MapInPlaceViewFormat(resource, desc);
}

void PrepareView(ID3D11Resource* resource, std::optional<D3D11_RENDER_TARGET_VIEW_DESC1>& desc)
{
   if (const DXGI_FORMAT format = FindBufferFormat(resource); format != DXGI_FORMAT_UNKNOWN)
   {
      if (!desc)
         desc = CD3D11_RENDER_TARGET_VIEW_DESC1(Internal::DescribeResource(resource)->samples > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D, format);
      else if (desc->Format == DXGI_FORMAT_UNKNOWN)
         desc->Format = format;
   }
   game_view_format = MapInPlaceViewFormat(resource, desc);
}

void PrepareView(ID3D11Resource* resource, std::optional<D3D11_UNORDERED_ACCESS_VIEW_DESC1>& desc)
{
   if (const DXGI_FORMAT format = FindBufferFormat(resource); format != DXGI_FORMAT_UNKNOWN)
   {
      if (!desc)
         desc = CD3D11_UNORDERED_ACCESS_VIEW_DESC1(D3D11_UAV_DIMENSION_TEXTURE2D, format);
      else if (desc->Format == DXGI_FORMAT_UNKNOWN)
         desc->Format = format;
   }
   game_view_format = MapInPlaceViewFormat(resource, desc);
}

void PrepareView(ID3D11Resource* resource, std::optional<D3D11_DEPTH_STENCIL_VIEW_DESC>& desc)
{
   game_view_format = MapInPlaceViewFormat(resource, desc);
}

const D3D11_SHADER_RESOURCE_VIEW_DESC1* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc,
   ID3D11ShaderResourceView* view, D3D11_SHADER_RESOURCE_VIEW_DESC1& game_desc)
{
   return UpgradeCreatedView(device, resource, desc, view, game_desc);
}

const D3D11_RENDER_TARGET_VIEW_DESC1* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_RENDER_TARGET_VIEW_DESC1* desc,
   ID3D11RenderTargetView* view, D3D11_RENDER_TARGET_VIEW_DESC1& game_desc)
{
   return UpgradeCreatedView(device, resource, desc, view, game_desc);
}

const D3D11_UNORDERED_ACCESS_VIEW_DESC1* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc,
   ID3D11UnorderedAccessView* view, D3D11_UNORDERED_ACCESS_VIEW_DESC1& game_desc)
{
   return UpgradeCreatedView(device, resource, desc, view, game_desc);
}

const D3D11_DEPTH_STENCIL_VIEW_DESC* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView* view,
   D3D11_DEPTH_STENCIL_VIEW_DESC& game_desc)
{
   return UpgradeCreatedView(device, resource, desc, view, game_desc);
}

void SwapViews(ID3D11DeviceContext* context, ShaderStage stage, UINT start, ID3D11ShaderResourceView** views, UINT count)
{
   if (!views)
      return;
   const bool track_indirect = Chains::TracksIndirect() && (stage == ShaderStage::Pixel || stage == ShaderStage::Compute);
   ContextChainState* state = track_indirect ? Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context) : nullptr;
   for (UINT i = 0; i < count; i++)
   {
      bool upgraded = false;
      if (HasAnyMirrors())
      {
         if (ID3D11ShaderResourceView* mirror = FindMirrorView(views[i]))
         {
            views[i] = mirror;
            upgraded = true;
         }
      }
      if (state && start + i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
      {
         if (stage == ShaderStage::Pixel)
            state->ps_srvs_upgraded[start + i] = upgraded;
         else
            state->cs_srvs_upgraded[start + i] = upgraded;
      }
   }
   if (state)
   {
      if (stage == ShaderStage::Pixel)
         state->any_ps_srvs_upgraded = std::ranges::any_of(state->ps_srvs_upgraded, [](bool v) { return v; });
      else
         state->any_cs_srvs_upgraded = std::ranges::any_of(state->cs_srvs_upgraded, [](bool v) { return v; });
   }
}

void SwapTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView*& depth_stencil)
{
   const bool scaling = Scaling::IsNeeded();
   if (!scaling && !HasAnyMirrors())
      return;
   ContextChainState* state = scaling ? Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context) : nullptr;
   if (state)
   {
      ComPtr<ID3D11Device> device;
      if (Scaling::IsAnyActive())
         context->GetDevice(&device);
      state->target_window = Scaling::GetActiveWindow(device.Get());
      state->target_scale = {1.f, 1.f};
      state->detached_depth.Reset();
   }
   if (!HasAnyMirrors())
      return;
   if (ID3D11DepthStencilView* mirror = FindUnscaledMirrorViewImpl(depth_stencil))
   {
      if (state)
         state->target_scale = GetMirrorScale(FindMirrorState<OwnedResource>(GetViewResource(depth_stencil)));
      depth_stencil = mirror;
   }
   count = views ? std::min<UINT>(count, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) : 0;
   std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets = {};
   std::array<const ResourceMirrorState*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> mirrors = {};
   bool any_live = false;
   for (UINT i = 0; i < count; i++)
   {
      ID3D11RenderTargetView* mirror = FindMirrorViewImpl(views[i]);
      targets[i] = mirror ? mirror : views[i];
      if (!state || !mirror || !Scaling::HasScaledMirrors())
         continue;
      mirrors[i] = FindStateOfMirror<OwnedResource>(GetViewResource(mirror));
      any_live |= mirrors[i] && mirrors[i] == FindLiveScaledMirrorState<OwnedResource>(GetViewResource(views[i]));
   }
   if (any_live && !IsUniform(count, targets.data()))
   {
      // Scaled or not together, by PrepareDrawOrDispatch
      any_live = false;
      for (UINT i = 0; i < count; i++)
      {
         ID3D11RenderTargetView* mirror = FindUnscaledMirrorViewImpl(views[i]);
         targets[i] = mirror ? mirror : views[i];
         mirrors[i] = nullptr;
      }
   }
   std::copy_n(targets.begin(), count, views);
   if (!state)
      return;
   for (UINT i = 0; i < count; i++)
   {
      if (mirrors[i] && mirrors[i]->is_scaled)
      {
         state->target_scale = GetMirrorScale(mirrors[i]);
         break;
      }
   }
   if (any_live && depth_stencil)
      state->detached_depth = std::exchange(depth_stencil, nullptr);
}

void SwapViews(ID3D11DeviceContext* context, ShaderStage stage, UINT start, ID3D11UnorderedAccessView** views, UINT count)
{
   if (!views)
      return;
   const bool track_indirect = Chains::TracksIndirect() && (stage == ShaderStage::Pixel || stage == ShaderStage::Compute);
   ContextChainState* state = track_indirect ? Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context) : nullptr;
   for (UINT i = 0; i < count; i++)
   {
      bool upgraded = false;
      if (HasAnyMirrors())
      {
         if (ID3D11UnorderedAccessView* mirror = FindMirrorView(views[i]))
         {
            views[i] = mirror;
            upgraded = true;
         }
      }
      if (state && start + i < D3D11_1_UAV_SLOT_COUNT)
      {
         if (stage == ShaderStage::Pixel)
            state->ps_uavs_upgraded[start + i] = upgraded;
         else
            state->cs_uavs_upgraded[start + i] = upgraded;
      }
   }
   if (state)
   {
      if (stage == ShaderStage::Pixel)
         state->any_ps_uavs_upgraded = std::ranges::any_of(state->ps_uavs_upgraded, [](bool v) { return v; });
      else
         state->any_cs_uavs_upgraded = std::ranges::any_of(state->cs_uavs_upgraded, [](bool v) { return v; });
   }
}

ID3D11RenderTargetView* Internal::FindScaledMirrorView(ID3D11RenderTargetView* view)
{
   return view ? FindScaledMirrorViewImpl(view, FindScaledMirrorState<OwnedResource>(GetViewResource(view))) : nullptr;
}

ID3D11UnorderedAccessView* Internal::FindScaledMirrorView(ID3D11UnorderedAccessView* view)
{
   return view ? FindScaledMirrorViewImpl(view, FindScaledMirrorState<OwnedResource>(GetViewResource(view))) : nullptr;
}

ID3D11RenderTargetView* Internal::FindUnscaledMirrorView(ID3D11RenderTargetView* view)
{
   return FindUnscaledMirrorViewImpl(view);
}

ID3D11ShaderResourceView* FindMirrorView(ID3D11ShaderResourceView* view)
{
   return FindMirrorViewImpl(view);
}

ID3D11RenderTargetView* FindMirrorView(ID3D11RenderTargetView* view)
{
   return FindMirrorViewImpl(view);
}

ID3D11UnorderedAccessView* FindMirrorView(ID3D11UnorderedAccessView* view)
{
   return FindMirrorViewImpl(view);
}

ID3D11DepthStencilView* FindMirrorView(ID3D11DepthStencilView* view)
{
   return FindMirrorViewImpl(view);
}

ID3D11View* FindMirrorView(ID3D11View* view)
{
   if (!view)
      return nullptr;
   if (!Scaling::IsNeeded())
   {
      if (const ViewState* state = Hooks::Lifetime::GetState<ViewState>(view))
         return state->mirror.Get();
      if (!Chains::IsNeeded())
         return nullptr;
   }
   ComPtr<ID3D11ShaderResourceView> srv;
   if (SUCCEEDED(view->QueryInterface(IID_PPV_ARGS(&srv))))
      return FindMirrorViewImpl(srv.Get());
   ComPtr<ID3D11RenderTargetView> rtv;
   if (SUCCEEDED(view->QueryInterface(IID_PPV_ARGS(&rtv))))
      return FindMirrorViewImpl(rtv.Get());
   ComPtr<ID3D11UnorderedAccessView> uav;
   if (SUCCEEDED(view->QueryInterface(IID_PPV_ARGS(&uav))))
      return FindMirrorViewImpl(uav.Get());
   ComPtr<ID3D11DepthStencilView> dsv;
   if (SUCCEEDED(view->QueryInterface(IID_PPV_ARGS(&dsv))))
      return FindMirrorViewImpl(dsv.Get());
   return nullptr;
}

ID3D11View* FindOriginalView(ID3D11View* mirror_view)
{
   if (!mirror_view || !HasAnyMirrors())
      return nullptr;
   const OriginalViewState* state = Hooks::Lifetime::GetState<OriginalViewState>(mirror_view);
   return state ? state->original : nullptr;
}

void TrackView(ID3D11Resource* resource, ID3D11View* view)
{
   RegisterViewResource(resource, view);
}

ID3D11Resource* GetViewResource(ID3D11View* view)
{
   if (!view)
      return nullptr;
   if (const ViewRegistration* registration = Hooks::Lifetime::GetState<ViewRegistration>(view); registration && registration->list)
   {
      std::scoped_lock lock(registration->list->mutex);
      if (registration->list->resource)
         return registration->list->resource;
   }
   ComPtr<ID3D11Resource> resource;
   view->GetResource(&resource);
   return resource.Get();
}

std::vector<ID3D11View*> GetResourceViews(ID3D11Resource* resource)
{
   if (!resource)
      return {};
   const ResourceViewListOwner* owner = Hooks::Lifetime::GetState<ResourceViewListOwner>(resource);
   if (!owner || !owner->list)
      return {};
   std::scoped_lock lock(owner->list->mutex);
   return owner->list->views;
}
} // namespace D3D11
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
