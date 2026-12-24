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

struct ViewState
{
   ComPtr<ID3D11View> mirror;
   ID3D11Resource* mirror_resource = nullptr;
   uint64_t generation = 0;

   ~ViewState() { CountView(-1); }
};

struct OriginalViewState
{
   ID3D11View* original = nullptr;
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

template <typename Desc, typename View>
View* CreateMirroredView(ID3D11Device* device, ID3D11Resource* resource, const Desc* desc, View* view)
{
   const ResourceMirrorState* state = FindMirrorState<OwnedResource>(resource);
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
   CountView(1);
   Hooks::Lifetime::SetState<ViewState>(view, std::move(mirror_view), state->mirror.Get(), state->generation);
   return raw;
}

template <typename View>
View* CreateMirrorViewLazily(View* view)
{
   if (!view)
      return nullptr;
   ID3D11Resource* resource = GetViewResource(view);
   const ResourceMirrorState* state = FindMirrorState<OwnedResource>(resource);
   if (!state)
      return nullptr;
   ComPtr<ID3D11Device> device;
   view->GetDevice(&device);
   if (!device)
      return nullptr;
   if constexpr (std::is_same_v<View, ID3D11ShaderResourceView>)
   {
      D3D11_SHADER_RESOURCE_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView(device.Get(), resource, &desc, view);
   }
   else if constexpr (std::is_same_v<View, ID3D11RenderTargetView>)
   {
      D3D11_RENDER_TARGET_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView(device.Get(), resource, &desc, view);
   }
   else if constexpr (std::is_same_v<View, ID3D11UnorderedAccessView>)
   {
      D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView(device.Get(), resource, &desc, view);
   }
   else if constexpr (std::is_same_v<View, ID3D11DepthStencilView>)
   {
      D3D11_DEPTH_STENCIL_VIEW_DESC desc;
      view->GetDesc(&desc);
      return CreateMirroredView(device.Get(), resource, &desc, view);
   }
   else
   {
      return nullptr;
   }
}

template <typename View>
View* FindMirrorViewImpl(View* view)
{
   if (!view)
      return nullptr;
   const bool scaled_mirrors_needed = Scaling::IsNeeded() && Scaling::GetOptions().mode == Scaling::Mode::ResourcesAndViewports;
   const ViewState* state = Hooks::Lifetime::GetState<ViewState>(view);
   if (state)
   {
      // Verify the underlying mirror wasn't invalidated/recreated (only possible when scaling is active)
      if (!scaled_mirrors_needed)
         return static_cast<View*>(state->mirror.Get());
      ID3D11Resource* resource = GetViewResource(view);
      const ResourceMirrorState* mirror = FindMirrorState<OwnedResource>(resource);
      if (mirror && mirror->mirror.Get() == state->mirror_resource && mirror->generation == state->generation)
         return static_cast<View*>(state->mirror.Get());
      if (!mirror)
      {
         if (Internal::HasSuspendedRuleMirrors())
         {
            ComPtr<ID3D11Device> device;
            view->GetDevice(&device);
            if (device && !Scaling::IsActive(device.Get()) && Internal::TryRestoreSuspendedRuleMirror(device.Get(), resource))
               return CreateMirrorViewLazily(view);
         }
         return nullptr;
      }
      return CreateMirrorViewLazily(view);
   }
   if (scaled_mirrors_needed && Internal::HasSuspendedRuleMirrors())
   {
      ID3D11Resource* resource = GetViewResource(view);
      if (!FindMirrorState<OwnedResource>(resource))
      {
         ComPtr<ID3D11Device> device;
         view->GetDevice(&device);
         if (device && !Scaling::IsActive(device.Get()))
            Internal::TryRestoreSuspendedRuleMirror(device.Get(), resource);
      }
   }
   if (Chains::IsNeeded() || scaled_mirrors_needed)
      return CreateMirrorViewLazily(view);
   return nullptr;
}

template <typename View>
bool Swap(View** views, UINT count)
{
   if (!views || (!HasAnyMirrors() && !Internal::HasSuspendedRuleMirrors()))
      return false;
   bool any = false;
   for (UINT i = 0; i < count; i++)
   {
      if (View* mirror = FindMirrorViewImpl(views[i]))
      {
         views[i] = mirror;
         any = true;
      }
   }
   return any;
}

template <typename Desc, typename View>
const Desc* UpgradeCreatedView(ID3D11Device* device, ID3D11Resource* resource, const Desc* desc, View* view, Desc& game_desc)
{
   RegisterViewResource(resource, view);
   CreateMirroredView(device, resource, desc, view);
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

void SwapViews(ID3D11ShaderResourceView** views, UINT count)
{
   Swap(views, count);
}

void SwapViews(ID3D11DeviceContext* context, ShaderStage stage, UINT start, ID3D11ShaderResourceView** views, UINT count)
{
   if (!views)
      return;
   const bool track_indirect = Chains::GetMode() >= Chains::Mode::DirectAndIndirect && (stage == ShaderStage::Pixel || stage == ShaderStage::Compute);
   ContextChainState* state = track_indirect ? Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context) : nullptr;
   for (UINT i = 0; i < count; i++)
   {
      bool upgraded = false;
      if (HasAnyMirrors() || Internal::HasSuspendedRuleMirrors())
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

void SwapViews(ID3D11RenderTargetView** views, UINT count)
{
   if (!views || (!HasAnyMirrors() && !Internal::HasSuspendedRuleMirrors()))
      return;
   if (count > 1 && Scaling::IsNeeded() && Scaling::GetOptions().mode == Scaling::Mode::ResourcesAndViewports)
   {
      std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> candidates = {};
      std::array<bool, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> is_scaled_mirror = {};
      const UINT clamped = std::min<UINT>(count, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
      bool any_scaled = false;
      bool mixed = false;
      Math::uint2 ref_size = {};
      for (UINT i = 0; i < clamped; i++)
      {
         if (!views[i])
            continue;
         ID3D11RenderTargetView* mirror = FindMirrorViewImpl(views[i]);
         candidates[i] = mirror ? mirror : views[i];
         ID3D11Resource* res = GetViewResource(views[i]);
         const ResourceMirrorState* ms = mirror ? FindMirrorState<OwnedResource>(res) : nullptr;
         Math::uint2 sz = {};
         if (ms)
         {
            sz = {ms->info.width, ms->info.height};
            if (ms->is_scaled)
            {
               is_scaled_mirror[i] = true;
               any_scaled = true;
            }
         }
         else if (const std::optional<Upgrade::TextureInfo> info = Internal::DescribeResource(res))
         {
            sz = {info->width, info->height};
         }
         if (sz.x != 0 && sz.y != 0)
         {
            if (ref_size.x == 0)
               ref_size = sz;
            else if (sz != ref_size)
               mixed = true;
         }
      }
      if (any_scaled && mixed)
      {
         // Skip swapping scaled RTVs so PrepareDrawOrDispatch handles MRT scaling atomically
         for (UINT i = 0; i < clamped; i++)
         {
            if (candidates[i] && !is_scaled_mirror[i])
               views[i] = candidates[i];
         }
         return;
      }
      for (UINT i = 0; i < clamped; i++)
      {
         if (candidates[i])
            views[i] = candidates[i];
      }
      return;
   }
   Swap(views, count);
}

void SwapViews(ID3D11UnorderedAccessView** views, UINT count)
{
   Swap(views, count);
}

void SwapViews(ID3D11DeviceContext* context, ShaderStage stage, UINT start, ID3D11UnorderedAccessView** views, UINT count)
{
   if (!views)
      return;
   const bool track_indirect = Chains::GetMode() >= Chains::Mode::DirectAndIndirect && (stage == ShaderStage::Pixel || stage == ShaderStage::Compute);
   ContextChainState* state = track_indirect ? Hooks::Lifetime::GetOrCreateStateCached<ContextChainState>(context) : nullptr;
   for (UINT i = 0; i < count; i++)
   {
      bool upgraded = false;
      if (HasAnyMirrors() || Internal::HasSuspendedRuleMirrors())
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

void SwapView(ID3D11DepthStencilView*& view)
{
   if (!HasAnyMirrors())
      return;
   if (ID3D11DepthStencilView* mirror = FindMirrorView(view))
      view = mirror;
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
