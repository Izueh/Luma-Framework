#include "Trace/DebugDraw.hpp"
#include "Trace/DebugDrawInternal.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <memory>
#include <mutex>

#include <wrl/client.h>

#include "Draw/D3D11/D3D11Draw.hpp"
#include "Game/Game.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace {
using Detail::DIM_BIT_2D;
using Detail::DIM_BIT_3D;
using Detail::DIM_BIT_ARRAY;
using Detail::DIM_BIT_MS;
using Detail::Slot;

struct D3D11Snapshot
{
   ID3D11Device* device = nullptr;
   ComPtr<ID3D11Resource> texture;
   ComPtr<ID3D11ShaderResourceView> srv;
   Slot slot = Slot::Texture2D;
   uint32_t dim_bits = DIM_BIT_2D;
   D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
   uint32_t width = 0;
   uint32_t height = 0;
   uint32_t depth = 0;
   uint32_t mips = 0;
   uint32_t array_size = 0;
   uint32_t sample_count = 1;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   DXGI_FORMAT srv_format = DXGI_FORMAT_UNKNOWN;
};

struct DeferredListState
{
   std::mutex mutex;
   uint64_t generation = 0;
   int32_t match_count = 0;
   int32_t captured_local_index = -1;
   D3D11Snapshot candidate;
};

D3D11Snapshot active_snapshot;
std::shared_ptr<Draw::D3D11::StateStack> frozen_input_state;

bool MatchesD3D11Target(ID3D11Resource* resource, uintptr_t address)
{
   if (!resource || !address)
      return false;
   if (reinterpret_cast<uintptr_t>(resource) == address)
      return true;
   if (ID3D11Resource* original = Resources::Mirrors::FindOriginal(resource))
      return reinterpret_cast<uintptr_t>(original) == address;
   if (ID3D11Resource* mirror = Resources::Mirrors::FindMirror(resource))
      return reinterpret_cast<uintptr_t>(mirror) == address;
   return false;
}

void UpdateSnapshotInfoLocked(const D3D11Snapshot& snapshot)
{
   if (!snapshot.srv)
   {
      Detail::snapshot_info.valid = false;
      return;
   }
   Detail::snapshot_info.valid = true;
   Detail::snapshot_info.format = snapshot.srv_format;
   const uint32_t third = snapshot.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? snapshot.depth : snapshot.array_size;
   Detail::snapshot_info.size = {snapshot.width, snapshot.height, third, snapshot.mips};
}

bool PopulateSnapshot(D3D11Snapshot& snapshot, ID3D11DeviceContext* context, ID3D11Resource* resource, DXGI_FORMAT view_format, bool stencil)
{
   if (!context || !resource)
   {
      snapshot = {};
      return false;
   }
   D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
   resource->GetType(&dim);
   if (dim == D3D11_RESOURCE_DIMENSION_BUFFER || dim == D3D11_RESOURCE_DIMENSION_UNKNOWN)
   {
      snapshot = {};
      return false;
   }
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (!device)
      return false;

   const auto resolve_srv_format = [&](DXGI_FORMAT resource_format, DXGI_FORMAT& fallback, DXGI_FORMAT& forced_resource_format) -> DXGI_FORMAT {
      DXGI_FORMAT fallback_forced = DXGI_FORMAT_UNKNOWN;
      fallback = Detail::GetReadableSrvFormat(resource_format, stencil, &fallback_forced);
      DXGI_FORMAT preferred_forced = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT preferred = view_format != DXGI_FORMAT_UNKNOWN ? Detail::GetReadableSrvFormat(view_format, stencil, &preferred_forced) : fallback;
      const DXGI_FORMAT res_typeless = Utils::Format::DXGI::GetTypeless(resource_format);
      const bool compatible = preferred == resource_format ||
         (res_typeless != DXGI_FORMAT_UNKNOWN && Utils::Format::DXGI::GetTypeless(preferred) == res_typeless) ||
         (Utils::Format::DXGI::IsDepthStencil(resource_format) &&
            (preferred == Utils::Format::DXGI::GetDepthReadFormat(resource_format, false) ||
               preferred == Utils::Format::DXGI::GetDepthReadFormat(resource_format, true)));
      if (!compatible)
      {
         preferred = fallback;
         preferred_forced = fallback_forced;
      }
      forced_resource_format = preferred_forced != DXGI_FORMAT_UNKNOWN ? preferred_forced : fallback_forced;
      return preferred != DXGI_FORMAT_UNKNOWN ? preferred : fallback;
   };

   if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
   {
      ComPtr<ID3D11Texture2D> src;
      if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&src))))
      {
         snapshot = {};
         return false;
      }
      D3D11_TEXTURE2D_DESC desc = {};
      src->GetDesc(&desc);
      DXGI_FORMAT fallback_srv_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT forced_resource_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT srv_format = resolve_srv_format(desc.Format, fallback_srv_format, forced_resource_format);
      if (srv_format == DXGI_FORMAT_UNKNOWN)
      {
         snapshot = {};
         return false;
      }
      const bool needs_new = !snapshot.texture || snapshot.device != device.Get() || snapshot.dimension != dim || snapshot.width != desc.Width ||
         snapshot.height != desc.Height || snapshot.mips != desc.MipLevels || snapshot.array_size != desc.ArraySize ||
         snapshot.sample_count != desc.SampleDesc.Count || snapshot.format != desc.Format || snapshot.srv_format != srv_format;
      if (needs_new)
      {
         D3D11_TEXTURE2D_DESC copy_desc = desc;
         copy_desc.Usage = D3D11_USAGE_DEFAULT;
         copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
         copy_desc.CPUAccessFlags = 0;
         // Strip cube/shared/gen-mips flags (matching 1.0) so cubemaps can be sampled as Texture2DArray
         copy_desc.MiscFlags = 0;
         if (forced_resource_format != DXGI_FORMAT_UNKNOWN)
            copy_desc.Format = forced_resource_format;
         else if (const DXGI_FORMAT typeless = Utils::Format::DXGI::GetTypeless(desc.Format); typeless != DXGI_FORMAT_UNKNOWN)
            copy_desc.Format = typeless;
         ComPtr<ID3D11Texture2D> copy;
         if (FAILED(device->CreateTexture2D(&copy_desc, nullptr, &copy)))
         {
            snapshot = {};
            return false;
         }
         D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
         srv_desc.Format = srv_format;
         const bool ms = desc.SampleDesc.Count > 1;
         const bool arr = desc.ArraySize > 1;
         Slot slot = Slot::Texture2D;
         uint32_t dim_bits = DIM_BIT_2D;
         if (ms && arr)
         {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
            srv_desc.Texture2DMSArray = {0, desc.ArraySize};
            slot = Slot::Texture2DMSArray;
            dim_bits = DIM_BIT_2D | DIM_BIT_MS | DIM_BIT_ARRAY;
         }
         else if (ms)
         {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            slot = Slot::Texture2DMS;
            dim_bits = DIM_BIT_2D | DIM_BIT_MS;
         }
         else if (arr)
         {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            srv_desc.Texture2DArray = {0, desc.MipLevels, 0, desc.ArraySize};
            slot = Slot::Texture2DArray;
            dim_bits = DIM_BIT_2D | DIM_BIT_ARRAY;
         }
         else
         {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv_desc.Texture2D = {0, desc.MipLevels};
            slot = Slot::Texture2D;
            dim_bits = DIM_BIT_2D;
         }
         ComPtr<ID3D11ShaderResourceView> srv;
         if (FAILED(device->CreateShaderResourceView(copy.Get(), &srv_desc, &srv)))
         {
            if (fallback_srv_format != DXGI_FORMAT_UNKNOWN && fallback_srv_format != srv_format)
            {
               srv_desc.Format = fallback_srv_format;
               srv_format = fallback_srv_format;
               device->CreateShaderResourceView(copy.Get(), &srv_desc, &srv);
            }
            if (!srv)
            {
               snapshot = {};
               return false;
            }
         }
         snapshot.device = device.Get();
         snapshot.texture = copy;
         snapshot.srv = srv;
         snapshot.slot = slot;
         snapshot.dim_bits = dim_bits;
         snapshot.dimension = dim;
         snapshot.width = desc.Width;
         snapshot.height = desc.Height;
         snapshot.depth = 1;
         snapshot.mips = desc.MipLevels;
         snapshot.array_size = desc.ArraySize;
         snapshot.sample_count = desc.SampleDesc.Count;
         snapshot.format = desc.Format;
         snapshot.srv_format = srv_format;
      }
      context->CopyResource(snapshot.texture.Get(), resource);
      return true;
   }
   if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
   {
      ComPtr<ID3D11Texture3D> src;
      if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&src))))
      {
         snapshot = {};
         return false;
      }
      D3D11_TEXTURE3D_DESC desc = {};
      src->GetDesc(&desc);
      DXGI_FORMAT fallback_srv_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT forced_resource_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT srv_format = resolve_srv_format(desc.Format, fallback_srv_format, forced_resource_format);
      if (srv_format == DXGI_FORMAT_UNKNOWN)
      {
         snapshot = {};
         return false;
      }
      const bool needs_new = !snapshot.texture || snapshot.device != device.Get() || snapshot.dimension != dim || snapshot.width != desc.Width ||
         snapshot.height != desc.Height || snapshot.depth != desc.Depth || snapshot.mips != desc.MipLevels || snapshot.format != desc.Format ||
         snapshot.srv_format != srv_format;
      if (needs_new)
      {
         D3D11_TEXTURE3D_DESC copy_desc = desc;
         copy_desc.Usage = D3D11_USAGE_DEFAULT;
         copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
         copy_desc.CPUAccessFlags = 0;
         copy_desc.MiscFlags = 0;
         if (forced_resource_format != DXGI_FORMAT_UNKNOWN)
            copy_desc.Format = forced_resource_format;
         else if (const DXGI_FORMAT typeless = Utils::Format::DXGI::GetTypeless(desc.Format); typeless != DXGI_FORMAT_UNKNOWN)
            copy_desc.Format = typeless;
         ComPtr<ID3D11Texture3D> copy;
         if (FAILED(device->CreateTexture3D(&copy_desc, nullptr, &copy)))
         {
            snapshot = {};
            return false;
         }
         D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {.Format = srv_format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D, .Texture3D = {0, desc.MipLevels}};
         ComPtr<ID3D11ShaderResourceView> srv;
         if (FAILED(device->CreateShaderResourceView(copy.Get(), &srv_desc, &srv)))
         {
            if (fallback_srv_format != DXGI_FORMAT_UNKNOWN && fallback_srv_format != srv_format)
            {
               srv_desc.Format = fallback_srv_format;
               srv_format = fallback_srv_format;
               device->CreateShaderResourceView(copy.Get(), &srv_desc, &srv);
            }
            if (!srv)
            {
               snapshot = {};
               return false;
            }
         }
         snapshot.device = device.Get();
         snapshot.texture = copy;
         snapshot.srv = srv;
         snapshot.slot = Slot::Texture3D;
         snapshot.dim_bits = DIM_BIT_3D;
         snapshot.dimension = dim;
         snapshot.width = desc.Width;
         snapshot.height = desc.Height;
         snapshot.depth = desc.Depth;
         snapshot.mips = desc.MipLevels;
         snapshot.array_size = 1;
         snapshot.sample_count = 1;
         snapshot.format = desc.Format;
         snapshot.srv_format = srv_format;
      }
      context->CopyResource(snapshot.texture.Get(), resource);
      return true;
   }
   if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D)
   {
      ComPtr<ID3D11Texture1D> src;
      if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&src))))
      {
         snapshot = {};
         return false;
      }
      D3D11_TEXTURE1D_DESC desc = {};
      src->GetDesc(&desc);
      DXGI_FORMAT fallback_srv_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT forced_resource_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT srv_format = resolve_srv_format(desc.Format, fallback_srv_format, forced_resource_format);
      if (srv_format == DXGI_FORMAT_UNKNOWN)
      {
         snapshot = {};
         return false;
      }
      const bool needs_new = !snapshot.texture || snapshot.device != device.Get() || snapshot.dimension != dim || snapshot.width != desc.Width ||
         snapshot.mips != desc.MipLevels || snapshot.array_size != desc.ArraySize || snapshot.format != desc.Format || snapshot.srv_format != srv_format;
      if (needs_new)
      {
         D3D11_TEXTURE1D_DESC copy_desc = desc;
         copy_desc.Usage = D3D11_USAGE_DEFAULT;
         copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
         copy_desc.CPUAccessFlags = 0;
         copy_desc.MiscFlags = 0;
         if (forced_resource_format != DXGI_FORMAT_UNKNOWN)
            copy_desc.Format = forced_resource_format;
         else if (const DXGI_FORMAT typeless = Utils::Format::DXGI::GetTypeless(desc.Format); typeless != DXGI_FORMAT_UNKNOWN)
            copy_desc.Format = typeless;
         ComPtr<ID3D11Texture1D> copy;
         if (FAILED(device->CreateTexture1D(&copy_desc, nullptr, &copy)))
         {
            snapshot = {};
            return false;
         }
         D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {.Format = srv_format};
         Slot slot = Slot::Texture1D;
         uint32_t dim_bits = 0;
         if (desc.ArraySize > 1)
         {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
            srv_desc.Texture1DArray = {0, desc.MipLevels, 0, desc.ArraySize};
            slot = Slot::Texture1DArray;
            dim_bits = DIM_BIT_ARRAY;
         }
         else
         {
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
            srv_desc.Texture1D = {0, desc.MipLevels};
            slot = Slot::Texture1D;
            dim_bits = 0;
         }
         ComPtr<ID3D11ShaderResourceView> srv;
         if (FAILED(device->CreateShaderResourceView(copy.Get(), &srv_desc, &srv)))
         {
            if (fallback_srv_format != DXGI_FORMAT_UNKNOWN && fallback_srv_format != srv_format)
            {
               srv_desc.Format = fallback_srv_format;
               srv_format = fallback_srv_format;
               device->CreateShaderResourceView(copy.Get(), &srv_desc, &srv);
            }
            if (!srv)
            {
               snapshot = {};
               return false;
            }
         }
         snapshot.device = device.Get();
         snapshot.texture = copy;
         snapshot.srv = srv;
         snapshot.slot = slot;
         snapshot.dim_bits = dim_bits;
         snapshot.dimension = dim;
         snapshot.width = desc.Width;
         snapshot.height = 1;
         snapshot.depth = 1;
         snapshot.mips = desc.MipLevels;
         snapshot.array_size = desc.ArraySize;
         snapshot.sample_count = 1;
         snapshot.format = desc.Format;
         snapshot.srv_format = srv_format;
      }
      context->CopyResource(snapshot.texture.Get(), resource);
      return true;
   }
   return false;
}

void SnapshotImmediate(ID3D11DeviceContext* context, ID3D11Resource* resource, DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN, bool stencil = false)
{
   std::scoped_lock lock(Detail::mutex);
   if (PopulateSnapshot(active_snapshot, context, resource, view_format, stencil))
   {
      UpdateSnapshotInfoLocked(active_snapshot);
      Detail::captured_this_frame = true;
   }
   else
   {
      active_snapshot = {};
      Detail::snapshot_info.valid = false;
      Detail::captured_this_frame = false;
   }
}

UINT GetMaxUavSlots(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   return device && device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
}

struct ExtractedView
{
   ComPtr<ID3D11Resource> resource;
   DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
};

ExtractedView ExtractViewD3D11(ID3D11DeviceContext* context, const PassTarget& target, bool is_compute)
{
   ExtractedView out;
   if (!context)
      return out;
   switch (target.mode)
   {
   case ViewMode::RenderTarget:
   {
      if (target.slot >= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
         break;
      std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs = {};
      context->OMGetRenderTargets(UINT(rtvs.size()), rtvs.data(), nullptr);
      if (rtvs[target.slot])
      {
         rtvs[target.slot]->GetResource(&out.resource);
         D3D11_RENDER_TARGET_VIEW_DESC desc = {};
         rtvs[target.slot]->GetDesc(&desc);
         out.view_format = desc.Format;
      }
      for (ID3D11RenderTargetView* rtv : rtvs)
      {
         if (rtv)
            rtv->Release();
      }
      break;
   }
   case ViewMode::Depth:
   case ViewMode::Stencil:
   {
      ComPtr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(0, nullptr, &dsv);
      if (dsv)
      {
         dsv->GetResource(&out.resource);
         D3D11_DEPTH_STENCIL_VIEW_DESC desc = {};
         dsv->GetDesc(&desc);
         out.view_format = desc.Format;
      }
      break;
   }
   case ViewMode::ShaderResource:
   {
      if (target.slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
         break;
      ComPtr<ID3D11ShaderResourceView> srv;
      switch (target.stage)
      {
      case ShaderStage::Vertex: context->VSGetShaderResources(target.slot, 1, &srv); break;
      case ShaderStage::Hull: context->HSGetShaderResources(target.slot, 1, &srv); break;
      case ShaderStage::Domain: context->DSGetShaderResources(target.slot, 1, &srv); break;
      case ShaderStage::Geometry: context->GSGetShaderResources(target.slot, 1, &srv); break;
      case ShaderStage::Compute: context->CSGetShaderResources(target.slot, 1, &srv); break;
      case ShaderStage::Pixel:
      default: context->PSGetShaderResources(target.slot, 1, &srv); break;
      }
      if (srv)
      {
         srv->GetResource(&out.resource);
         D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
         srv->GetDesc(&desc);
         out.view_format = desc.Format;
      }
      break;
   }
   case ViewMode::UnorderedAccess:
   {
      const UINT max_uavs = GetMaxUavSlots(context);
      if (target.slot >= max_uavs)
         break;
      ComPtr<ID3D11UnorderedAccessView> uav;
      if (is_compute)
         context->CSGetUnorderedAccessViews(target.slot, 1, &uav);
      else
         context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, target.slot, 1, &uav);
      if (uav)
      {
         uav->GetResource(&out.resource);
         D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
         uav->GetDesc(&desc);
         out.view_format = desc.Format;
      }
      break;
   }
   default: break;
   }
   return out;
}

void RecordDeferredCandidate(ID3D11DeviceContext* context, const PassTarget& target, ID3D11Resource* resource, DXGI_FORMAT view_format, bool stencil)
{
   DeferredListState* state = Hooks::Lifetime::GetOrCreateStateCached<DeferredListState>(context);
   if (!state)
      return;
   const uint64_t generation = Detail::target_generation.load(std::memory_order_acquire);
   std::scoped_lock lock(state->mutex);
   if (state->generation != generation)
   {
      state->generation = generation;
      state->match_count = 0;
      state->captured_local_index = -1;
      state->candidate = {};
   }
   const int32_t local_index = state->match_count++;
   const int32_t wanted_offset = Detail::expected_local_offset.load(std::memory_order_relaxed);
   // At most 1 snapshot texture per deferred context: overwrite on every match for "last" (-1), or capture at the learned local offset
   if (target.instance < 0 || local_index == wanted_offset)
   {
      if (PopulateSnapshot(state->candidate, context, resource, view_format, stencil))
         state->captured_local_index = local_index;
   }
}

void CaptureViewD3D11(ID3D11DeviceContext* context, const PassTarget& target, bool is_compute)
{
   if (!context)
      return;
   const ExtractedView view = ExtractViewD3D11(context, target, is_compute);
   const bool stencil = target.mode == ViewMode::Stencil;
   if (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED)
      RecordDeferredCandidate(context, target, view.resource.Get(), view.view_format, stencil);
   else
      SnapshotImmediate(context, view.resource.Get(), view.view_format, stencil);
}

// Clones a bound resource for FreezeInputs (matching Luma 1.0's DrawStateStack::Clone)
ComPtr<ID3D11Resource> CloneResource(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* src)
{
   if (!device || !context || !src)
      return nullptr;
   D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
   src->GetType(&dim);
   if (dim == D3D11_RESOURCE_DIMENSION_BUFFER)
   {
      ComPtr<ID3D11Buffer> buf;
      if (FAILED(src->QueryInterface(IID_PPV_ARGS(&buf))))
         return nullptr;
      D3D11_BUFFER_DESC desc = {};
      buf->GetDesc(&desc);
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags &= ~D3D11_RESOURCE_MISC_SHARED;
      ComPtr<ID3D11Buffer> copy;
      if (FAILED(device->CreateBuffer(&desc, nullptr, &copy)))
         return nullptr;
      context->CopyResource(copy.Get(), src);
      return copy;
   }
   if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
   {
      ComPtr<ID3D11Texture2D> tex;
      if (FAILED(src->QueryInterface(IID_PPV_ARGS(&tex))))
         return nullptr;
      D3D11_TEXTURE2D_DESC desc = {};
      tex->GetDesc(&desc);
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags &= ~(D3D11_RESOURCE_MISC_GENERATE_MIPS | D3D11_RESOURCE_MISC_SHARED);
      ComPtr<ID3D11Texture2D> copy;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &copy)))
         return nullptr;
      context->CopyResource(copy.Get(), src);
      return copy;
   }
   if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D)
   {
      ComPtr<ID3D11Texture3D> tex;
      if (FAILED(src->QueryInterface(IID_PPV_ARGS(&tex))))
         return nullptr;
      D3D11_TEXTURE3D_DESC desc = {};
      tex->GetDesc(&desc);
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags &= ~(D3D11_RESOURCE_MISC_GENERATE_MIPS | D3D11_RESOURCE_MISC_SHARED);
      ComPtr<ID3D11Texture3D> copy;
      if (FAILED(device->CreateTexture3D(&desc, nullptr, &copy)))
         return nullptr;
      context->CopyResource(copy.Get(), src);
      return copy;
   }
   if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D)
   {
      ComPtr<ID3D11Texture1D> tex;
      if (FAILED(src->QueryInterface(IID_PPV_ARGS(&tex))))
         return nullptr;
      D3D11_TEXTURE1D_DESC desc = {};
      tex->GetDesc(&desc);
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags &= ~(D3D11_RESOURCE_MISC_GENERATE_MIPS | D3D11_RESOURCE_MISC_SHARED);
      ComPtr<ID3D11Texture1D> copy;
      if (FAILED(device->CreateTexture1D(&desc, nullptr, &copy)))
         return nullptr;
      context->CopyResource(copy.Get(), src);
      return copy;
   }
   return nullptr;
}

// Restores the pass inputs cloned the first time it drew since they were frozen, so a shader can be edited live on them (matching Luma 1.0)
void ApplyFreezeInputsD3D11(ID3D11DeviceContext* context, bool is_dispatch)
{
   std::shared_ptr<Draw::D3D11::StateStack> frozen;
   {
      std::scoped_lock lock(Detail::mutex);
      frozen = frozen_input_state;
   }
   Hooks::Scope::Guard scope;
   if (!frozen)
   {
      ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      if (!device)
         return;
      auto stack = std::make_shared<Draw::D3D11::StateStack>();
      const Shaders::StageSet active_stages = is_dispatch ? Shaders::COMPUTE_STAGES : Shaders::GRAPHICS_STAGES;
      // Keep RTVs, UAVs and shaders untouched so live editing of custom shaders works (matching Luma 1.0)
      stack->mask = {
         .shader_resources = active_stages,
         .constant_buffers = active_stages,
         .samplers = active_stages,
      };
      Draw::D3D11::Save(context, *stack);
      for (size_t s = 0; s < stack->stages.size(); s++)
      {
         Draw::D3D11::StageState& st = stack->stages[s];
         for (ComPtr<ID3D11ShaderResourceView>& srv : st.shader_resources)
         {
            if (!srv)
               continue;
            ComPtr<ID3D11Resource> src;
            srv->GetResource(&src);
            if (ComPtr<ID3D11Resource> cloned = CloneResource(device.Get(), context, src.Get()))
            {
               D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
               srv->GetDesc(&desc);
               ComPtr<ID3D11ShaderResourceView> cloned_srv;
               if (SUCCEEDED(device->CreateShaderResourceView(cloned.Get(), &desc, &cloned_srv)))
                  srv = cloned_srv;
            }
         }
         for (ComPtr<ID3D11Buffer>& cb : st.constant_buffers)
         {
            if (!cb)
               continue;
            if (ComPtr<ID3D11Resource> cloned = CloneResource(device.Get(), context, cb.Get()))
            {
               ComPtr<ID3D11Buffer> cloned_cb;
               if (SUCCEEDED(cloned.As(&cloned_cb)))
                  cb = cloned_cb;
            }
         }
      }
      std::scoped_lock lock(Detail::mutex);
      if (!frozen_input_state)
         frozen_input_state = stack;
      frozen = frozen_input_state;
   }
   if (frozen)
      Draw::D3D11::Restore(context, *frozen);
}

std::shared_ptr<Draw::D3D11::StateStack> SaveFullStateD3D11(ID3D11DeviceContext* context, bool is_dispatch)
{
   Hooks::Scope::Guard scope;
   auto stack = std::make_shared<Draw::D3D11::StateStack>();
   if (is_dispatch)
   {
      stack->mask = {
         .shaders = Shaders::COMPUTE_STAGES,
         .shader_resources = Shaders::COMPUTE_STAGES,
         .constant_buffers = Shaders::COMPUTE_STAGES,
         .samplers = Shaders::COMPUTE_STAGES,
         .unordered_access = Shaders::COMPUTE_STAGES,
      };
   }
   else
   {
      stack->mask = Draw::FULL_GRAPHICS;
   }
   Draw::D3D11::Save(context, *stack);
   return stack;
}

bool MatchesCurrentD3D11Pass(ID3D11DeviceContext* context, Shaders::StageSet stages, const PassTarget& target, const Options& options)
{
   if (!target.luma_pass.empty() || !stages.Has(target.stage))
      return false;
   const Shaders::Variants::D3D11::BoundShaders* bound = Shaders::Variants::D3D11::GetBoundShaders(context);
   const Shaders::Database::Shader* shader = bound ? bound->shaders[size_t(target.stage)] : nullptr;
   if (!shader)
      return false;
   const uint64_t pipeline_hash = uint64_t(shader->hash);
   const uintptr_t native_object = reinterpret_cast<uintptr_t>(bound->game_shaders[size_t(target.stage)]);
   return Detail::MatchesPassIdentity(target, options, pipeline_hash, shader->hash, native_object, GetCurrentThreadId());
}

ExtractedView FindBoundOutputD3D11(ID3D11DeviceContext* context, uintptr_t address, bool is_compute)
{
   ExtractedView match;
   if (!is_compute)
   {
      std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs = {};
      ComPtr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(UINT(rtvs.size()), rtvs.data(), &dsv);
      for (ID3D11RenderTargetView* rtv : rtvs)
      {
         if (!match.resource && rtv)
         {
            ComPtr<ID3D11Resource> res;
            rtv->GetResource(&res);
            if (MatchesD3D11Target(res.Get(), address))
            {
               D3D11_RENDER_TARGET_VIEW_DESC desc = {};
               rtv->GetDesc(&desc);
               match = {std::move(res), desc.Format};
            }
         }
         if (rtv)
            rtv->Release();
      }
      if (!match.resource && dsv)
      {
         ComPtr<ID3D11Resource> res;
         dsv->GetResource(&res);
         if (MatchesD3D11Target(res.Get(), address))
         {
            D3D11_DEPTH_STENCIL_VIEW_DESC desc = {};
            dsv->GetDesc(&desc);
            match = {std::move(res), desc.Format};
         }
      }
   }
   if (!match.resource)
   {
      const UINT max_uavs = GetMaxUavSlots(context);
      std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> uavs = {};
      if (is_compute)
         context->CSGetUnorderedAccessViews(0, max_uavs, uavs.data());
      else
         context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, max_uavs, uavs.data());
      for (UINT i = 0; i < max_uavs; i++)
      {
         if (!match.resource && uavs[i])
         {
            ComPtr<ID3D11Resource> res;
            uavs[i]->GetResource(&res);
            if (MatchesD3D11Target(res.Get(), address))
            {
               D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
               uavs[i]->GetDesc(&desc);
               match = {std::move(res), desc.Format};
            }
         }
         if (uavs[i])
            uavs[i]->Release();
      }
   }
   return match;
}

ExtractedView FindBoundSrvD3D11(ID3D11DeviceContext* context, uintptr_t address, Shaders::StageSet stages)
{
   ExtractedView match;
   std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> srvs = {};
   const auto scan = [&](ShaderStage stage) {
      if (match.resource || !stages.Has(stage))
         return;
      srvs = {};
      switch (stage)
      {
      case ShaderStage::Vertex: context->VSGetShaderResources(0, UINT(srvs.size()), srvs.data()); break;
      case ShaderStage::Hull: context->HSGetShaderResources(0, UINT(srvs.size()), srvs.data()); break;
      case ShaderStage::Domain: context->DSGetShaderResources(0, UINT(srvs.size()), srvs.data()); break;
      case ShaderStage::Geometry: context->GSGetShaderResources(0, UINT(srvs.size()), srvs.data()); break;
      case ShaderStage::Pixel: context->PSGetShaderResources(0, UINT(srvs.size()), srvs.data()); break;
      case ShaderStage::Compute: context->CSGetShaderResources(0, UINT(srvs.size()), srvs.data()); break;
      default: break;
      }
      for (ID3D11ShaderResourceView* srv : srvs)
      {
         if (!match.resource && srv)
         {
            ComPtr<ID3D11Resource> res;
            srv->GetResource(&res);
            if (MatchesD3D11Target(res.Get(), address))
            {
               D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
               srv->GetDesc(&desc);
               match = {std::move(res), desc.Format};
            }
         }
         if (srv)
            srv->Release();
      }
   };
   for (const ShaderStage stage : {ShaderStage::Pixel, ShaderStage::Compute, ShaderStage::Vertex, ShaderStage::Geometry, ShaderStage::Hull, ShaderStage::Domain})
      scan(stage);
   return match;
}
} // namespace

namespace Detail {
void ClearD3D11StateLocked(bool clear_frozen_inputs)
{
   active_snapshot = {};
   if (clear_frozen_inputs)
      frozen_input_state.reset();
}

void ResetD3D11FrozenInputsLocked()
{
   frozen_input_state.reset();
}
} // namespace Detail

// D3D11 capture, command-list tracking, and bind
void CaptureD3D11(ID3D11DeviceContext* context, ID3D11Resource* resource)
{
   const uintptr_t address = Detail::target_address.load(std::memory_order_acquire);
   if (!context || !MatchesD3D11Target(resource, address))
      return;
   if (ID3D11Resource* mirror = Resources::Mirrors::FindMirror(resource))
      resource = mirror;
   SnapshotImmediate(context, resource);
}

D3D11DrawGuard BeginCallD3D11(ID3D11DeviceContext* context, Shaders::StageSet stages, bool is_dispatch)
{
   D3D11DrawGuard guard;
   guard.is_dispatch = is_dispatch;
   if (!IsActive() || !context || !Detail::pass_active.load(std::memory_order_acquire))
      return guard;
   std::optional<PassTarget> target;
   Options options;
   {
      std::scoped_lock lock(Detail::mutex);
      target = Detail::pass_target;
      options = Detail::current_options;
   }
   if (!target || !MatchesCurrentD3D11Pass(context, stages, *target, options))
      return guard;
   guard.matched = true;
   if (options.freeze_inputs)
      ApplyFreezeInputsD3D11(context, is_dispatch);
   // Cache pre-draw state only if a game draw callback could replace this pass (matching 1.0 BeginGameDraw)
   if (!options.replaced_pass && Game::Registry::HasDrawCallbacks<Api::D3D11>())
      guard.pre_draw_state = SaveFullStateD3D11(context, is_dispatch);
   if (!is_dispatch && options.disable_blends)
   {
      Hooks::Scope::Guard scope;
      auto blend_stack = std::make_shared<Draw::D3D11::StateStack>();
      blend_stack->mask = {.blend = true};
      Draw::D3D11::Save(context, *blend_stack);
      guard.saved_blend_state = std::move(blend_stack);
      context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      guard.disabled_blends = true;
   }
   return guard;
}

bool CaptureCallD3D11(const Game::D3D11::Call& call, Shaders::StageSet stages, bool handled, const D3D11DrawGuard& guard)
{
   const auto restore_blend = [&]() {
      if (guard.disabled_blends && guard.saved_blend_state && call.context)
      {
         Hooks::Scope::Guard scope;
         Draw::D3D11::Restore(call.context, *static_cast<const Draw::D3D11::StateStack*>(guard.saved_blend_state.get()));
      }
   };

   if (!IsActive() || !call.context)
   {
      restore_blend();
      return handled;
   }
   if (!Detail::pass_active.load(std::memory_order_acquire))
   {
      restore_blend();
      const uintptr_t address = Detail::target_address.load(std::memory_order_acquire);
      if (!address)
         return handled;
      const bool is_compute = call.dispatch != nullptr;
      if (const ExtractedView output = FindBoundOutputD3D11(call.context, address, is_compute); output.resource)
      {
         // Run the draw/dispatch first so we snapshot what this call wrote rather than the previous frame
         if (!handled)
         {
            Game::RunOriginal(call);
            handled = true;
         }
         SnapshotImmediate(call.context, output.resource.Get(), output.view_format);
         return handled;
      }
      if (const ExtractedView srv = FindBoundSrvD3D11(call.context, address, stages); srv.resource)
         SnapshotImmediate(call.context, srv.resource.Get(), srv.view_format);
      return handled;
   }

   std::optional<PassTarget> target;
   Options options;
   {
      std::scoped_lock lock(Detail::mutex);
      target = Detail::pass_target;
      options = Detail::current_options;
   }
   if (!target || (!guard.matched && !MatchesCurrentD3D11Pass(call.context, stages, *target, options)))
   {
      restore_blend();
      return handled;
   }

   const bool deferred = call.context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED;
   if (!deferred && !Detail::IsTargetInstance(Detail::frame_instance_counter, target->instance))
   {
      restore_blend();
      return handled;
   }

   // A replaced pass is read back as the game drew it, unless asked otherwise (matching Luma 1.0 EndGameDraw)
   const bool read_original = guard.replaced && !options.replaced_pass && guard.pre_draw_state != nullptr;
   std::shared_ptr<Draw::D3D11::StateStack> post_draw_state;
   if (!handled && target->mode != ViewMode::ShaderResource)
   {
      Game::RunOriginal(call);
      handled = true;
   }
   else if (read_original)
   {
      post_draw_state = SaveFullStateD3D11(call.context, call.dispatch != nullptr);
      Hooks::Scope::Guard scope;
      Draw::D3D11::Restore(call.context, *static_cast<const Draw::D3D11::StateStack*>(guard.pre_draw_state.get()));
   }

   CaptureViewD3D11(call.context, *target, call.dispatch != nullptr);

   if (read_original && post_draw_state)
   {
      Hooks::Scope::Guard scope;
      Draw::D3D11::Restore(call.context, *post_draw_state);
   }
   restore_blend();
   return handled;
}

void FinishCommandListD3D11(ID3D11DeviceContext* context, ID3D11CommandList* command_list)
{
   if (!context || !command_list)
      return;
   DeferredListState* src = Hooks::Lifetime::GetState<DeferredListState>(context);
   if (!src)
      return;
   uint64_t generation = 0;
   int32_t match_count = 0;
   int32_t captured_local_index = -1;
   D3D11Snapshot candidate;
   {
      std::scoped_lock lock(src->mutex);
      if (src->match_count <= 0)
         return;
      generation = src->generation;
      match_count = src->match_count;
      captured_local_index = src->captured_local_index;
      candidate = std::move(src->candidate);
      src->match_count = 0;
      src->captured_local_index = -1;
      src->candidate = {};
   }
   if (DeferredListState* dst = Hooks::Lifetime::SetState<DeferredListState>(command_list))
   {
      dst->generation = generation;
      dst->match_count = match_count;
      dst->captured_local_index = captured_local_index;
      dst->candidate = std::move(candidate);
   }
}

void ExecuteCommandListD3D11(ID3D11DeviceContext* context, ID3D11CommandList* command_list)
{
   if (!context || !command_list)
      return;
   DeferredListState* src = Hooks::Lifetime::GetState<DeferredListState>(command_list);
   if (!src)
      return;
   uint64_t generation = 0;
   int32_t match_count = 0;
   int32_t captured_local_index = -1;
   D3D11Snapshot candidate;
   {
      std::scoped_lock lock(src->mutex);
      if (src->match_count <= 0)
         return;
      generation = src->generation;
      match_count = src->match_count;
      captured_local_index = src->captured_local_index;
      candidate = src->candidate; // Copy because a command list may be executed more than once
   }
   if (generation != Detail::target_generation.load(std::memory_order_acquire))
      return;

   if (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED)
   {
      DeferredListState* dst = Hooks::Lifetime::GetOrCreateStateCached<DeferredListState>(context);
      if (!dst)
         return;
      std::scoped_lock lock(dst->mutex);
      if (dst->generation != generation)
      {
         dst->generation = generation;
         dst->match_count = 0;
         dst->captured_local_index = -1;
         dst->candidate = {};
      }
      if (candidate.srv && captured_local_index >= 0)
      {
         dst->captured_local_index = dst->match_count + captured_local_index;
         dst->candidate = std::move(candidate);
      }
      dst->match_count += match_count;
      return;
   }

   std::scoped_lock lock(Detail::mutex);
   if (!Detail::pass_target)
      return;
   const int32_t target_instance = Detail::pass_target->instance;
   const int32_t start = Detail::frame_instance_counter.fetch_add(match_count, std::memory_order_relaxed);
   if (target_instance < 0)
   {
      if (candidate.srv)
      {
         active_snapshot = std::move(candidate);
         UpdateSnapshotInfoLocked(active_snapshot);
         Detail::captured_this_frame = true;
      }
   }
   else if (target_instance >= start && target_instance < start + match_count)
   {
      const int32_t needed_offset = target_instance - start;
      // Self-corrects in 1 frame if parallel list counts shift, keeping VRAM to 1 texture per matching list
      Detail::expected_local_offset.store(needed_offset, std::memory_order_relaxed);
      if (captured_local_index == needed_offset && candidate.srv)
      {
         active_snapshot = std::move(candidate);
         UpdateSnapshotInfoLocked(active_snapshot);
         Detail::captured_this_frame = true;
      }
   }
}

void CaptureLumaPassD3D11(ID3D11DeviceContext* context, std::string_view pass_name)
{
   if (!Detail::pass_active.load(std::memory_order_relaxed) || !context)
      return;
   std::optional<PassTarget> target;
   Options options;
   {
      std::scoped_lock lock(Detail::mutex);
      target = Detail::pass_target;
      options = Detail::current_options;
   }
   if (!target || target->luma_pass.empty() || target->luma_pass != pass_name)
      return;
   if (options.filter_by_thread && target->thread_id != 0 && target->thread_id != GetCurrentThreadId())
      return;
   if (context->GetType() != D3D11_DEVICE_CONTEXT_DEFERRED && !Detail::IsTargetInstance(Detail::frame_instance_counter, target->instance))
      return;
   CaptureViewD3D11(context, *target, false);
}

void CaptureSrPassD3D11(ID3D11DeviceContext* context, std::string_view pass_name, ID3D11Resource* color, ID3D11Resource* depth,
   ID3D11Resource* motion_vectors, ID3D11Resource* exposure, ID3D11Resource* reactive, ID3D11Resource* transparency, ID3D11Resource* output)
{
   if (!IsActive() || !context)
      return;
   const std::array<ID3D11Resource*, 6> inputs = {color, depth, motion_vectors, exposure, reactive, transparency};
   if (Detail::pass_active.load(std::memory_order_acquire))
   {
      const std::optional<PassTarget> target = GetPassTarget();
      if (!target || target->luma_pass.empty() || target->luma_pass != pass_name)
         return;
      if (!Detail::IsTargetInstance(Detail::frame_instance_counter, target->instance))
         return;
      ID3D11Resource* chosen = nullptr;
      if (target->mode == ViewMode::RenderTarget && target->slot == 0)
         chosen = output;
      else if (target->mode == ViewMode::ShaderResource && target->slot < inputs.size())
         chosen = inputs[target->slot];
      if (chosen)
      {
         Hooks::Scope::Guard scope;
         SnapshotImmediate(context, chosen);
      }
      return;
   }
   const uintptr_t address = Detail::target_address.load(std::memory_order_acquire);
   if (!address)
      return;
   if (MatchesD3D11Target(output, address))
   {
      Hooks::Scope::Guard scope;
      SnapshotImmediate(context, output);
      return;
   }
   for (ID3D11Resource* res : inputs)
   {
      if (MatchesD3D11Target(res, address))
      {
         Hooks::Scope::Guard scope;
         SnapshotImmediate(context, res);
         return;
      }
   }
}

void CaptureBoundD3D11(ID3D11DeviceContext* context)
{
   if (!IsActive() || !context)
      return;
   const uintptr_t address = Detail::target_address.load(std::memory_order_acquire);
   if (!address)
      return;
   if (const ExtractedView output = FindBoundOutputD3D11(context, address, false); output.resource)
   {
      SnapshotImmediate(context, output.resource.Get(), output.view_format);
      return;
   }
   if (const ExtractedView compute_output = FindBoundOutputD3D11(context, address, true); compute_output.resource)
   {
      SnapshotImmediate(context, compute_output.resource.Get(), compute_output.view_format);
      return;
   }
   if (const ExtractedView srv = FindBoundSrvD3D11(context, address, Shaders::GRAPHICS_STAGES | Shaders::COMPUTE_STAGES); srv.resource)
      SnapshotImmediate(context, srv.resource.Get(), srv.view_format);
}

bool BindD3D11(ID3D11DeviceContext* context, uint32_t& custom_data_2, float& custom_data_3)
{
   if (!IsActive() || !context)
      return false;
   std::scoped_lock lock(Detail::mutex);
   if (!active_snapshot.srv || !Detail::HasFreshSnapshotLocked())
      return false;
   ID3D11ShaderResourceView* srv = active_snapshot.srv.Get();
   context->PSSetShaderResources(UINT(active_snapshot.slot), 1, &srv);
   const Options effective = ResolveBindOptions(Detail::current_options, active_snapshot.srv_format);
   custom_data_2 = PackFlags(effective, active_snapshot.dim_bits);
   custom_data_3 = float(std::max(effective.mip_level, 0));
   return true;
}

void ReleaseD3D11(const ID3D11Device* device)
{
   std::scoped_lock lock(Detail::mutex);
   if (active_snapshot.device == device)
   {
      Detail::ClearD3D11StateLocked(true);
      Detail::snapshot_info = {};
      Detail::captured_this_frame = false;
      Detail::captured_prev_frame = false;
   }
}
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
