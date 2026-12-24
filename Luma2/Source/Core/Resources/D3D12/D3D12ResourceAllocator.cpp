#include "Resources/D3D12/D3D12ResourceAllocator.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <wrl/client.h>

#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Allocator {
namespace D3D12 {
namespace {
using Internal::counters;

// Non-shader-visible descriptors of one type, in heaps of DESCRIPTORS_PER_HEAP added as needed. A key keeps its descriptors for the
// device's life, so none is ever freed.
struct DescriptorHeaps
{
   static constexpr uint32_t DESCRIPTORS_PER_HEAP = 64;
   D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
   std::vector<ComPtr<ID3D12DescriptorHeap>> heaps;
   uint32_t used = DESCRIPTORS_PER_HEAP; // In the last heap
   uint32_t increment = 0;

   D3D12_CPU_DESCRIPTOR_HANDLE Allocate(ID3D12Device* device)
   {
      if (used == DESCRIPTORS_PER_HEAP)
      {
         const D3D12_DESCRIPTOR_HEAP_DESC desc = {type, DESCRIPTORS_PER_HEAP, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
         ComPtr<ID3D12DescriptorHeap> heap;
         Hooks::Scope::Guard scope;
         if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap))))
            return {};
         heaps.push_back(std::move(heap));
         increment = device->GetDescriptorHandleIncrementSize(type);
         used = 0;
      }
      return {heaps.back()->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(used++) * increment};
   }
};

struct Slot
{
   uint64_t key = 0;
   std::string name;
   Hooks::Lifetime::D3D12::RetainedObject object;
   TextureDesc desc; // `name` points at `Slot::name`
   uint64_t bytes = 0;
   D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
   D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
   D3D12_CPU_DESCRIPTOR_HANDLE srv = {};
   D3D12_CPU_DESCRIPTOR_HANDLE uav = {};
   D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
};

struct TransientEntry
{
   ComPtr<ID3D12Resource> resource;
   D3D12_RESOURCE_DESC desc = {};
   D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
   uint64_t bytes = 0;
   bool stale = false; // Invalidated while a list still used it: dropped once idle, never handed out again
};

// In the device's private data. The textures hold the device: everything is released when the game releases it.
struct DeviceState
{
   std::mutex mutex; // After the database's, before RetainedObject::mutex
   bool released = false;
   std::vector<std::unique_ptr<Slot>> slots; // Never erased: a key keeps its descriptors
   DescriptorHeaps rtv_heaps = {.type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV};
   DescriptorHeaps srv_uav_heaps = {.type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV};
   DescriptorHeaps dsv_heaps = {.type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV};
   std::vector<std::unique_ptr<TransientEntry>> transients;
};

DeviceState* GetDeviceState(ID3D12Device* device)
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
   return {.resource = static_cast<ID3D12Resource*>(slot.object.object.Get()), .rtv = slot.rtv, .srv = slot.srv, .uav = slot.uav, .dsv = slot.dsv, .desc = slot.desc, .state = slot.state};
}

D3D12_RESOURCE_FLAGS GetFlags(Usage usage)
{
   D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
   if (HasUsage(usage, Usage::RenderTarget))
      flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   if (HasUsage(usage, Usage::UnorderedAccess))
      flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
   if (HasUsage(usage, Usage::DepthStencil))
   {
      flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
      if (!HasUsage(usage, Usage::ShaderRead))
         flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
   }
   return flags;
}

uint64_t GetBytes(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc)
{
   return device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
}

// Only the pool holds it after every using list has executed and been reset or released.
bool IsIdle(ID3D12Resource* resource)
{
   resource->AddRef();
   return resource->Release() == 1;
}

// Caller holds state.mutex.
void DropIdleStale(DeviceState& state)
{
   std::erase_if(state.transients, [](const std::unique_ptr<TransientEntry>& entry) {
      if (!entry->stale || !IsIdle(entry->resource.Get()))
         return false;
      counters.transient_textures--;
      counters.transient_bytes -= int64_t(entry->bytes);
      return true;
   });
}

// Caller holds the state's lock
void Drop(Slot& slot)
{
   if (!slot.object.current.load(std::memory_order_relaxed))
      return;
   counters.textures--;
   counters.bytes -= int64_t(slot.bytes);
   Hooks::Lifetime::D3D12::Replace(slot.object, nullptr);
   slot.bytes = 0;
}

void WriteViews(ID3D12Device* device, DeviceState& state, Slot& slot, ID3D12Resource* resource)
{
   // A typeless texture's views read and write it as its default typed format (a depth family's: its depth)
   const bool typeless = Utils::Format::DXGI::IsTypeless(slot.desc.format);
   const DXGI_FORMAT typed = Utils::Format::DXGI::GetDefaultTyped(slot.desc.format);
   const bool is_3d = slot.desc.depth > 1;
   const D3D12_RENDER_TARGET_VIEW_DESC rtv_desc = {.Format = typed, .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D};
   D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {.Format = typed,
      .ViewDimension = is_3d ? D3D12_SRV_DIMENSION_TEXTURE3D : D3D12_SRV_DIMENSION_TEXTURE2D,
      .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
   D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {.Format = typed,
      .ViewDimension = is_3d ? D3D12_UAV_DIMENSION_TEXTURE3D : D3D12_UAV_DIMENSION_TEXTURE2D};
   if (is_3d)
   {
      srv_desc.Texture3D = {.MipLevels = 1};
      uav_desc.Texture3D = {.WSize = slot.desc.depth};
   }
   else
   {
      srv_desc.Texture2D = {.MipLevels = 1};
   }
   const Usage usage = slot.desc.usage;
   Hooks::Scope::Guard scope;
   if (!is_3d && HasUsage(usage, Usage::RenderTarget))
   {
      if (!slot.rtv.ptr)
         slot.rtv = state.rtv_heaps.Allocate(device);
      if (slot.rtv.ptr)
         device->CreateRenderTargetView(resource, typeless ? &rtv_desc : nullptr, slot.rtv);
   }
   // A typeless depth stencil texture needs its user's view
   if (!is_3d && HasUsage(usage, Usage::DepthStencil) && !typeless)
   {
      if (!slot.dsv.ptr)
         slot.dsv = state.dsv_heaps.Allocate(device);
      if (slot.dsv.ptr)
         device->CreateDepthStencilView(resource, nullptr, slot.dsv);
   }
   if (HasUsage(usage, Usage::ShaderRead))
   {
      if (!slot.srv.ptr)
         slot.srv = state.srv_uav_heaps.Allocate(device);
      if (slot.srv.ptr)
         device->CreateShaderResourceView(resource, typeless ? &srv_desc : nullptr, slot.srv);
   }
   if (HasUsage(usage, Usage::UnorderedAccess))
   {
      if (!slot.uav.ptr)
         slot.uav = state.srv_uav_heaps.Allocate(device);
      if (slot.uav.ptr)
         device->CreateUnorderedAccessView(resource, nullptr, typeless ? &uav_desc : nullptr, slot.uav);
   }
}
} // namespace

void CreateDeviceObjects(ID3D12Device* device)
{
   if (device && !GetDeviceState(device))
      Hooks::Lifetime::SetState<DeviceState>(device);
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   state->released = true;
   for (const std::unique_ptr<Slot>& slot : state->slots)
      Drop(*slot);
   for (const std::unique_ptr<TransientEntry>& entry : state->transients)
   {
      counters.transient_textures--;
      counters.transient_bytes -= int64_t(entry->bytes);
   }
   state->transients.clear();
   state->rtv_heaps.heaps.clear();
   state->srv_uav_heaps.heaps.clear();
   state->dsv_heaps.heaps.clear();
}

std::optional<Texture> Acquire(ID3D12Device* device, uint64_t key, const TextureDesc& desc, D3D12_RESOURCE_STATES initial_state)
{
   DeviceState* state = GetDeviceState(device);
   if (!state || desc.width == 0 || desc.height == 0 || desc.depth == 0 || desc.format == DXGI_FORMAT_UNKNOWN)
      return std::nullopt;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return std::nullopt;
   Slot* slot = FindSlot(*state, key);
   if (!slot)
   {
      slot = state->slots.emplace_back(std::make_unique<Slot>()).get();
      slot->key = key;
   }
   if (slot->object.current.load(std::memory_order_relaxed) && Fits(slot->desc, desc))
      return ToTexture(*slot);

   const bool is_3d = desc.depth > 1;
   const D3D12_RESOURCE_DESC resource_desc = {is_3d ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, desc.width, desc.height,
      desc.depth, 1, desc.format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, GetFlags(desc.usage)};
   const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
   ComPtr<ID3D12Resource> resource;
   {
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resource_desc, initial_state, nullptr, IID_PPV_ARGS(&resource))))
      {
         Log::Error("Resources: couldn't create {} ({}x{}x{}, format {})", desc.name, desc.width, desc.height, desc.depth, int(desc.format));
         return std::nullopt;
      }
      const std::string name = std::format("Luma {}", desc.name);
      resource->SetName(std::wstring(name.begin(), name.end()).c_str());
   }
   Drop(*slot);
   slot->name = desc.name;
   slot->desc = desc;
   slot->desc.name = slot->name;
   slot->state = initial_state;
   slot->bytes = GetBytes(device, resource_desc);
   WriteViews(device, *state, *slot, resource.Get());
   counters.textures++;
   counters.bytes += int64_t(slot->bytes);
   counters.created++;
   Hooks::Lifetime::D3D12::Replace(slot->object, std::move(resource));
   Texture texture = ToTexture(*slot);
   texture.created = true;
   return texture;
}

std::optional<Texture> Find(ID3D12Device* device, uint64_t key)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return std::nullopt;
   std::scoped_lock lock(state->mutex);
   const Slot* slot = FindSlot(*state, key);
   if (!slot || !slot->object.current.load(std::memory_order_relaxed))
      return std::nullopt;
   return ToTexture(*slot);
}

std::optional<ReferencedTexture> ReferenceWithState(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, uint64_t key, ID3D12Resource* expected)
{
   DeviceState* state = command_list ? GetDeviceState(device) : nullptr;
   if (!state)
      return std::nullopt;
   std::scoped_lock lock(state->mutex);
   Slot* slot = FindSlot(*state, key);
   if (!slot || !slot->object.object || (expected && slot->object.object.Get() != expected))
      return std::nullopt;
   auto* resource = static_cast<ID3D12Resource*>(Hooks::Lifetime::D3D12::Reference(command_list, slot->object));
   return ReferencedTexture{resource, slot->state};
}

ID3D12Resource* Reference(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, uint64_t key)
{
   const auto texture = ReferenceWithState(command_list, device, key);
   return texture ? texture->resource : nullptr;
}

void SetState(ID3D12Device* device, uint64_t key, D3D12_RESOURCE_STATES resource_state, ID3D12Resource* expected)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (Slot* slot = FindSlot(*state, key); slot && (!expected || slot->object.object.Get() == expected))
      slot->state = resource_state;
}

void Release(ID3D12Device* device, uint64_t key)
{
   DeviceState* state = GetDeviceState(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (Slot* slot = FindSlot(*state, key))
      Drop(*slot);
}

void Invalidate(ID3D12Device* device, Database::Invalidation reason)
{
   DeviceState* state = GetDeviceState(device);
   if (!state || reason == Database::Invalidation::None)
      return;
   std::scoped_lock lock(state->mutex);
   for (const std::unique_ptr<Slot>& slot : state->slots)
   {
      if (Database::HasInvalidation(slot->desc.invalidation, reason))
         Drop(*slot);
   }
   for (const std::unique_ptr<TransientEntry>& entry : state->transients)
      entry->stale = true;
   DropIdleStale(*state);
}

void Transient::Transition(ID3D12GraphicsCommandList* command_list, D3D12_RESOURCE_STATES state)
{
   auto* transient = static_cast<TransientEntry*>(entry);
   if (!transient || transient->state == state)
      return;
   D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
   barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, transient->state, state};
   Hooks::Scope::Guard scope;
   command_list->ResourceBarrier(1, &barrier);
   transient->state = state;
}

void Transient::SetState(D3D12_RESOURCE_STATES state)
{
   if (auto* transient = static_cast<TransientEntry*>(entry))
      transient->state = state;
}

namespace {
bool SameDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
   return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height && a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels &&
      a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality && a.Layout == b.Layout && a.Flags == b.Flags;
}
} // namespace

Transient AcquireTransient(ID3D12GraphicsCommandList* command_list, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state)
{
   Transient transient;
   if (!command_list)
      return transient;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return transient;
   DeviceState* device_state = GetDeviceState(device.Get());
   if (!device_state)
      return transient;
   TransientEntry* entry = nullptr;
   {
      std::scoped_lock lock(device_state->mutex);
      if (device_state->released)
         return transient;
      Hooks::Scope::Guard scope;
      DropIdleStale(*device_state);
      for (const std::unique_ptr<TransientEntry>& candidate : device_state->transients)
      {
         if (!candidate->stale && SameDesc(candidate->desc, desc) && IsIdle(candidate->resource.Get()))
         {
            entry = candidate.get();
            break;
         }
      }
      if (entry)
         counters.transient_hits++;
      else
      {
         const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
         ComPtr<ID3D12Resource> resource;
         if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource))))
            return transient;
         resource->SetName(L"Luma transient");
         entry = device_state->transients.emplace_back(std::make_unique<TransientEntry>()).get();
         entry->resource = std::move(resource);
         entry->desc = desc;
         entry->state = state;
         entry->bytes = GetBytes(device.Get(), desc);
         counters.transient_textures++;
         counters.transient_bytes += int64_t(entry->bytes);
         counters.transient_misses++;
      }
      // The list holds it from here: it stays out of the pool until the list has executed and been reset
      Hooks::Lifetime::D3D12::RetainedObject holder;
      Hooks::Lifetime::D3D12::Replace(holder, entry->resource);
      if (!Hooks::Lifetime::D3D12::Reference(command_list, holder))
         return transient;
   }
   transient.resource = entry->resource.Get();
   transient.entry = entry;
   transient.Transition(command_list, state);
   return transient;
}
} // namespace D3D12
} // namespace Allocator
} // namespace Resources
} // namespace Luma
