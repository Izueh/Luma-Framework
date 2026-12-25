#include "Resources/D3D11/D3D11ResourceAllocator.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <dxgi.h>
#include <wrl/client.h>

#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Allocator {
namespace D3D11 {
namespace {

using Internal::counters;

struct Slot
{
   uint64_t key = 0;
   std::string name;
   ComPtr<ID3D11Texture2D> resource;
   ComPtr<ID3D11ShaderResourceView> srv;
   ComPtr<ID3D11RenderTargetView> rtv;
   ComPtr<ID3D11UnorderedAccessView> uav;
   ComPtr<ID3D11DepthStencilView> dsv;
   ComPtr<ID3D12Resource> shared;
   TextureDesc desc; // `name` points at `Slot::name`
   uint64_t bytes = 0;
};

struct Retired
{
   ComPtr<ID3D12Resource> resource;
   ComPtr<ID3D12Fence> fence;
   uint64_t fence_value = 0;
};

struct TransientEntry
{
   ComPtr<ID3D11Texture2D> resource;
   D3D11_TEXTURE2D_DESC desc = {};
   uint64_t bytes = 0;
   bool in_use = false;
   bool stale = false; // Invalidated while in use: dropped when it comes back
};

// In the device's private data. The textures hold the device: everything is released when the game releases it.
struct DeviceState
{
   std::mutex mutex;
   bool released = false;
   std::vector<std::unique_ptr<Slot>> slots;
   std::vector<Retired> retired;
   std::vector<std::unique_ptr<TransientEntry>> transients;
};

DeviceState* GetDeviceState(ID3D11Device* device)
{
   return device ? Hooks::Lifetime::GetState<DeviceState>(device) : nullptr;
}

Slot* FindSlot(DeviceState& state, uint64_t key)
{
   const auto it = std::ranges::find_if(state.slots, [key](const std::unique_ptr<Slot>& slot) { return slot->key == key; });
   return it != state.slots.end() ? it->get() : nullptr;
}

Texture ToTexture(const Slot& slot)
{
   return {.resource = slot.resource.Get(), .srv = slot.srv.Get(), .rtv = slot.rtv.Get(), .uav = slot.uav.Get(), .dsv = slot.dsv.Get(), .shared = slot.shared.Get(), .desc = slot.desc};
}

UINT GetBindFlags(Usage usage)
{
   UINT flags = 0;
   if (HasUsage(usage, Usage::ShaderRead))
      flags |= D3D11_BIND_SHADER_RESOURCE;
   if (HasUsage(usage, Usage::RenderTarget))
      flags |= D3D11_BIND_RENDER_TARGET;
   if (HasUsage(usage, Usage::UnorderedAccess))
      flags |= D3D11_BIND_UNORDERED_ACCESS;
   if (HasUsage(usage, Usage::DepthStencil))
      flags |= D3D11_BIND_DEPTH_STENCIL;
   return flags;
}

uint64_t GetBytes(UINT width, UINT height, DXGI_FORMAT format)
{
   return uint64_t(width) * height * Utils::Format::DXGI::GetBitsPerPixel(format) / 8;
}

// Caller holds the state's lock. A shared texture's D3D12 side goes too: DropShared keeps it until the GPU is done.
void Drop(Slot& slot)
{
   if (!slot.resource)
      return;
   counters.textures--;
   counters.bytes -= int64_t(slot.bytes);
   slot.resource.Reset();
   slot.srv.Reset();
   slot.rtv.Reset();
   slot.uav.Reset();
   slot.dsv.Reset();
   slot.bytes = 0;
   slot.shared.Reset();
}

void DropShared(DeviceState& state, Slot& slot, const SharedWith& shared)
{
   if (slot.shared && shared.fence && shared.fence->GetCompletedValue() < shared.fence_value)
      state.retired.push_back({std::move(slot.shared), shared.fence, shared.fence_value});
   Drop(slot);
}

void ReleaseRetired(DeviceState& state)
{
   std::erase_if(state.retired, [](const Retired& retired) { return retired.fence->GetCompletedValue() >= retired.fence_value; });
}
} // namespace

void CreateDeviceObjects(ID3D11Device* device)
{
   if (device && !GetDeviceState(device))
      Hooks::Lifetime::SetState<DeviceState>(device);
}

void ReleaseDeviceObjects(ID3D11Device* device)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   state->released = true;
   for (const std::unique_ptr<Slot>& slot : state->slots)
      Drop(*slot);
   state->slots.clear();
   // The interop that shared them has waited for its queue before this
   state->retired.clear();
   for (const std::unique_ptr<TransientEntry>& entry : state->transients)
   {
      counters.transient_textures--;
      counters.transient_bytes -= int64_t(entry->bytes);
   }
   state->transients.clear();
}

std::optional<Texture> Acquire(ID3D11Device* device, uint64_t key, const TextureDesc& desc, const SharedWith& shared)
{
   DeviceState* state = GetDeviceState(device);
   if (!state || desc.width == 0 || desc.height == 0 || desc.format == DXGI_FORMAT_UNKNOWN || (desc.sharing == Sharing::D3D12 && !shared.device))
      return std::nullopt;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return std::nullopt;
   ReleaseRetired(*state);
   Slot* slot = FindSlot(*state, key);
   if (!slot)
   {
      slot = state->slots.emplace_back(std::make_unique<Slot>()).get();
      slot->key = key;
   }
   if (slot->resource && Fits(slot->desc, desc))
      return ToTexture(*slot);

   const D3D11_TEXTURE2D_DESC texture_desc = {
      .Width = desc.width,
      .Height = desc.height,
      .MipLevels = 1,
      .ArraySize = 1,
      .Format = desc.format,
      .SampleDesc = {1, 0},
      .Usage = D3D11_USAGE_DEFAULT,
      .BindFlags = GetBindFlags(desc.usage),
      .MiscFlags = desc.sharing == Sharing::D3D12 ? UINT(D3D11_RESOURCE_MISC_SHARED) : 0u,
   };
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11Texture2D> resource;
   ComPtr<ID3D12Resource> opened;
   HRESULT result = device->CreateTexture2D(&texture_desc, nullptr, &resource);
   const char* operation = "create";
   if (SUCCEEDED(result) && desc.sharing == Sharing::D3D12)
   {
      ComPtr<IDXGIResource> dxgi_resource;
      HANDLE handle = nullptr;
      operation = "share";
      result = resource.As(&dxgi_resource);
      if (SUCCEEDED(result))
         result = dxgi_resource->GetSharedHandle(&handle);
      if (SUCCEEDED(result))
      {
         operation = "open on DX12";
         result = shared.device->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
      }
   }
   if (FAILED(result))
   {
      Log::Error("Resources: couldn't {} {} ({}x{}, format {}), hr = {:#010x}", operation, desc.name, desc.width, desc.height, int(desc.format), uint32_t(result));
      return std::nullopt;
   }
   const std::string debug_name = std::format("Luma {}", desc.name);
   resource->SetPrivateData(WKPDID_D3DDebugObjectName, UINT(debug_name.size()), debug_name.data());

   DropShared(*state, *slot, shared);
   slot->name = desc.name;
   slot->desc = desc;
   slot->desc.name = slot->name;
   slot->resource = std::move(resource);
   slot->shared = std::move(opened);
   // A typeless texture's views read and write it as its default typed format (a depth family's: its depth). Its depth stencil
   // view is its user's.
   const bool typeless = Utils::Format::DXGI::IsTypeless(desc.format);
   const DXGI_FORMAT typed = Utils::Format::DXGI::GetDefaultTyped(desc.format);
   const D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {.Format = typed, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = {0, 1}};
   const D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {.Format = typed, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D};
   const D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {.Format = typed, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D};
   if (HasUsage(desc.usage, Usage::ShaderRead))
      device->CreateShaderResourceView(slot->resource.Get(), typeless ? &srv_desc : nullptr, &slot->srv);
   if (HasUsage(desc.usage, Usage::RenderTarget))
      device->CreateRenderTargetView(slot->resource.Get(), typeless ? &rtv_desc : nullptr, &slot->rtv);
   if (HasUsage(desc.usage, Usage::UnorderedAccess))
      device->CreateUnorderedAccessView(slot->resource.Get(), typeless ? &uav_desc : nullptr, &slot->uav);
   if (HasUsage(desc.usage, Usage::DepthStencil) && !typeless)
      device->CreateDepthStencilView(slot->resource.Get(), nullptr, &slot->dsv);
   slot->bytes = GetBytes(desc.width, desc.height, desc.format);
   counters.textures++;
   counters.bytes += int64_t(slot->bytes);
   counters.created++;
   Texture texture = ToTexture(*slot);
   texture.created = true;
   return texture;
}

std::optional<Texture> Find(ID3D11Device* device, uint64_t key)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return std::nullopt;
   std::scoped_lock lock(state->mutex);
   const Slot* slot = FindSlot(*state, key);
   if (!slot || !slot->resource)
      return std::nullopt;
   return ToTexture(*slot);
}

void Release(ID3D11Device* device, uint64_t key, const SharedWith& shared)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (Slot* slot = FindSlot(*state, key))
      DropShared(*state, *slot, shared);
}

void Invalidate(ID3D11Device* device, Database::Invalidation reason)
{
   DeviceState* state = GetDeviceState(device);
   if (!state || reason == Database::Invalidation::None)
      return;
   std::scoped_lock lock(state->mutex);
   for (const std::unique_ptr<Slot>& slot : state->slots)
   {
      // A shared texture is the interop's: it releases it with its fence
      if (slot->desc.sharing == Sharing::None && Database::HasInvalidation(slot->desc.invalidation, reason))
         Drop(*slot);
   }
   // The pool's sizes followed the old resolution
   std::erase_if(state->transients, [](const std::unique_ptr<TransientEntry>& entry) {
      if (entry->in_use)
      {
         entry->stale = true;
         return false;
      }
      counters.transient_textures--;
      counters.transient_bytes -= int64_t(entry->bytes);
      return true;
   });
}

void ReleaseRetired(ID3D11Device* device)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   ReleaseRetired(*state);
}

Transient::Transient(Transient&& other) noexcept
    : resource(std::exchange(other.resource, nullptr)), entry(std::exchange(other.entry, nullptr)), state(std::exchange(other.state, nullptr))
{
}

Transient& Transient::operator=(Transient&& other) noexcept
{
   if (this != &other)
   {
      this->~Transient();
      resource = std::exchange(other.resource, nullptr);
      entry = std::exchange(other.entry, nullptr);
      state = std::exchange(other.state, nullptr);
   }
   return *this;
}

Transient::~Transient()
{
   auto* device_state = static_cast<DeviceState*>(state);
   auto* transient = static_cast<TransientEntry*>(entry);
   if (!device_state || !transient)
      return;
   std::scoped_lock lock(device_state->mutex);
   transient->in_use = false;
   if (transient->stale)
   {
      std::erase_if(device_state->transients, [transient](const std::unique_ptr<TransientEntry>& candidate) {
         if (candidate.get() != transient)
            return false;
         counters.transient_textures--;
         counters.transient_bytes -= int64_t(candidate->bytes);
         return true;
      });
   }
   resource = nullptr;
   entry = nullptr;
   state = nullptr;
}

Transient AcquireTransient(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc)
{
   Transient transient;
   DeviceState* device_state = GetDeviceState(device);
   if (!device_state)
      return transient;
   std::scoped_lock lock(device_state->mutex);
   if (device_state->released)
      return transient;
   TransientEntry* entry = nullptr;
   for (const std::unique_ptr<TransientEntry>& candidate : device_state->transients)
   {
      if (!candidate->in_use && !candidate->stale && std::memcmp(&candidate->desc, &desc, sizeof(desc)) == 0)
      {
         entry = candidate.get();
         break;
      }
   }
   if (entry)
      counters.transient_hits++;
   else
   {
      ComPtr<ID3D11Texture2D> resource;
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &resource)))
         return transient;
      entry = device_state->transients.emplace_back(std::make_unique<TransientEntry>()).get();
      entry->resource = std::move(resource);
      entry->desc = desc;
      entry->bytes = GetBytes(desc.Width, desc.Height, desc.Format) * std::max<UINT>(desc.ArraySize, 1);
      counters.transient_textures++;
      counters.transient_bytes += int64_t(entry->bytes);
      counters.transient_misses++;
   }
   entry->in_use = true;
   transient.resource = entry->resource.Get();
   transient.entry = entry;
   transient.state = device_state;
   return transient;
}
} // namespace D3D11
} // namespace Allocator
} // namespace Resources
} // namespace Luma
