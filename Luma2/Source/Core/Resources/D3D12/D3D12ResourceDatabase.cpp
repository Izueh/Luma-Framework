#include "Resources/D3D12/D3D12ResourceDatabase.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include <DDSTextureLoader12.h>

#include "Settings/SettingsRegistry.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceTagPolicy.hpp"
#include "Resources/TextureLoader.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12RootSignatures.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Debug.hpp"
#include "Log/Log.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Database {
namespace {

using D3D12::NO_TABLE;
using D3D12::TextureEntriesBySlot;

constexpr uint64_t CHUNK_SIZE = 256 * 1024;
constexpr uint64_t CBV_ALIGNMENT = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
// Each layout has its own range of the tail's fixed section
constexpr uint32_t FIXED_TABLES = HeapTail::D3D12::FIXED_SIZE / Bindings::D3D12_TEXTURE_REGISTERS;
// Layouts beyond the fixed heap tail use the existing per-list ring, just like runtime textures.
constexpr uint32_t MAX_TABLES = 4 * FIXED_TABLES;

// Registered layouts never change: read without the lock below `table_count`
std::mutex tables_mutex; // Never held with another
std::array<TextureEntriesBySlot, MAX_TABLES> tables;
std::atomic<uint32_t> table_count = 0;
std::atomic<uint32_t> texture_count = 0;

struct LoadedDdsTexture
{
   ComPtr<ID3D12Resource> resource;
   D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
};

// Part of an upload heap buffer, mapped for its life. Lists that wrote into it hold the buffer until they've executed: a full chunk
// is dropped and the next one created.
struct Chunk
{
   Hooks::Lifetime::D3D12::RetainedObject object;
   std::byte* mapped = nullptr;
   D3D12_GPU_VIRTUAL_ADDRESS address = 0;
   uint64_t used = 0;
};

struct RuntimeSlot
{
   // A Reference tag and its state where tagged. Cleared at present.
   ComPtr<ID3D12Resource> tagged;
   D3D12_RESOURCE_STATES tagged_state = D3D12_RESOURCE_STATE_COMMON;
   TagPolicy policy;

   // The allocator's selected texture, if available this frame (no Reference tag).
   std::optional<uint64_t> GetOwnKey(uint64_t name_hash) const
   {
      return policy.AvailableOwnKey(name_hash);
   }
};

// In the device's private data. Its chunk holds the device: released when the game releases it.
struct DeviceResources
{
   std::mutex mutex; // After the SR device mutex during SR draws, before RetainedObject::mutex.
   std::unique_ptr<Chunk> chunk;
   bool released = false;
   // Per entry (null for other kinds), made before any list records: read without the lock
   std::vector<LoadedDdsTexture> dds_textures;
   // Per entry RuntimeTexture slots
   std::deque<RuntimeSlot> runtime;
};

std::atomic<uint64_t> ring_bytes = 0;
std::atomic<uint32_t> chunks = 0;

struct RootArg
{
   enum class Kind : uint8_t
   {
      None,
      Table,
      Descriptor,
   };
   Kind kind = Kind::None;
   uint64_t value = 0; // GPU descriptor handle ptr or GPU VA
};

// Luma's clone of a table the game bound, for a scaling window
struct TableClone
{
   uint64_t game = 0;
   uint64_t window = 0;
   D3D12_GPU_DESCRIPTOR_HANDLE table = {};
};

struct CommandListBindingState
{
   DeviceResources* device_resources = nullptr;
   WriteTarget target;
   bool found = false;
   bool bundle = false; // Inherits its root arguments: the list that runs it binds Luma's
   // Per Luma root parameter (LumaCBuffers::GetRootIndex): what was uploaded for this list, at which address
   std::array<Database::Upload, Shaders::RootSignatures::D3D12::LUMA_PARAMETER_COUNT> uploads;
   std::array<D3D12_GPU_VIRTUAL_ADDRESS, Shaders::RootSignatures::D3D12::LUMA_PARAMETER_COUNT> addresses = {};
   std::vector<std::byte> written;
   // [compute]: the first of Luma's parameters in the bound signature (UINT32_MAX: not extended or none) and what's set there
   std::array<uint32_t, 2> luma_parameter = {UINT32_MAX, UINT32_MAX};
   std::array<std::array<D3D12_GPU_VIRTUAL_ADDRESS, Shaders::RootSignatures::D3D12::LUMA_PARAMETER_COUNT>, 2> set = {};
   // [compute]: whether the bound signature has Luma's texture table, and the table set there
   std::array<bool, 2> luma_table = {};
   std::array<UINT64, 2> table_set = {};
   ID3D12DescriptorHeap* heap = nullptr; // The CBV/SRV/UAV heap bound, when it has Luma's tail
   // Full bound state for bound-resource lookup and restoration after SR / custom passes
   std::array<ID3D12DescriptorHeap*, 2> bound_heaps = {};
   uint32_t bound_heap_count = 0;
   std::array<ID3D12RootSignature*, 2> root_signatures = {};
   std::array<const Shaders::Database::D3D12::RootLayout*, 2> root_layouts = {};
   std::array<std::vector<RootArg>, 2> root_args;
   std::vector<std::vector<UINT>> compute_constants;
   std::vector<TableClone> compute_clones; // Per root parameter
   ID3D12PipelineState* pipeline = nullptr;
   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs = {};
   uint32_t rtv_count = 0;
   bool rtv_single_range = false;
   bool has_dsv = false;
   D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
   // Reuse the copy's descriptor table while the source view and heap match.
   ID3D12Resource* copy_source = nullptr;
   std::optional<D3D12_SHADER_RESOURCE_VIEW_DESC> copy_source_desc;
   ID3D12DescriptorHeap* copy_table_heap = nullptr;
   D3D12_GPU_DESCRIPTOR_HANDLE copy_table = {};
};

std::atomic<uint32_t> view_tables = 0;

CommandListBindingState* GetCommandListBindings(ID3D12GraphicsCommandList* command_list)
{
   CommandListBindingState* bindings = Hooks::Lifetime::GetOrCreateStateCached<CommandListBindingState>(command_list);
   if (!bindings || bindings->found)
      return bindings;
   bindings->found = true;
   bindings->bundle = command_list->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return bindings;
   bindings->device_resources = Hooks::Lifetime::GetState<DeviceResources>(device.Get());
   bindings->target = {device.Get(), Devices::Find(device.Get())};
   return bindings;
}

// With the device resources locked
bool NewChunk(ID3D12Device* device, DeviceResources& device_resources)
{
   const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD};
   const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, CHUNK_SIZE, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
   ComPtr<ID3D12Resource> buffer;
   void* mapped = nullptr;
   Hooks::Scope::Guard scope;
   if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer))) ||
      FAILED(buffer->Map(0, nullptr, &mapped)))
   {
      Log::Error("D3D12: Luma's cbuffer memory ({} KB) couldn't be created", CHUNK_SIZE / 1024);
      return false;
   }
   auto chunk = std::make_unique<Chunk>();
   chunk->mapped = static_cast<std::byte*>(mapped);
   chunk->address = buffer->GetGPUVirtualAddress();
   Hooks::Lifetime::D3D12::Replace(chunk->object, std::move(buffer));
   device_resources.chunk = std::move(chunk);
   chunks++;
   return true;
}

// `write` fills the `size` bytes at the address returned, 0 if there's no memory. The list holds the chunk until it executed.
template <typename Write>
D3D12_GPU_VIRTUAL_ADDRESS UploadBytes(ID3D12GraphicsCommandList* command_list, const CommandListBindingState& bindings, uint32_t size, Write&& write)
{
   DeviceResources& device_resources = *bindings.device_resources;
   const uint64_t aligned = (uint64_t(size) + CBV_ALIGNMENT - 1) / CBV_ALIGNMENT * CBV_ALIGNMENT;
   std::scoped_lock lock(device_resources.mutex);
   if (device_resources.released)
      return 0;
   if ((!device_resources.chunk || device_resources.chunk->used + aligned > CHUNK_SIZE) && !NewChunk(std::get<ID3D12Device*>(bindings.target.device), device_resources))
      return 0;
   Chunk& chunk = *device_resources.chunk;
   if (!Hooks::Lifetime::D3D12::Reference(command_list, chunk.object))
      return 0;
   write(std::span(chunk.mapped + chunk.used, size));
   const D3D12_GPU_VIRTUAL_ADDRESS address = chunk.address + chunk.used;
   chunk.used += aligned;
   ring_bytes += aligned;
   return address;
}

void UploadEntry(ID3D12GraphicsCommandList* command_list, CommandListBindingState& bindings, uint32_t index, const Entry& entry, const CustomData& custom)
{
   bindings.target.position_scale = Mirrors::D3D12::GetPositionScale(command_list);
   UploadIfDirty(entry, bindings.uploads[index], bindings.written, custom, bindings.target, [&](auto&& write) {
      bindings.addresses[index] = UploadBytes(command_list, bindings, entry.size, write);
      return bindings.addresses[index] != 0;
   });
}

void Bind(ID3D12GraphicsCommandList* command_list, CommandListBindingState& bindings, bool compute, uint32_t index)
{
   const uint32_t first = bindings.luma_parameter[compute];
   const D3D12_GPU_VIRTUAL_ADDRESS address = bindings.addresses[index];
   if (first == UINT32_MAX || !address || bindings.set[compute][index] == address)
      return;
   Hooks::Scope::Guard scope;
   if (compute)
      command_list->SetComputeRootConstantBufferView(first + index, address);
   else
      command_list->SetGraphicsRootConstantBufferView(first + index, address);
   bindings.set[compute][index] = address;
}

// Copies `subresources` into `texture` (in COPY_DEST, as the DDS loader creates it) on a copy queue of Luma's, and waits. A texture
// used on a copy queue decays to COMMON, from which the game's queues promote it to a shader resource implicitly.
HRESULT Upload(ID3D12Device* device, ID3D12Resource* texture, std::span<const D3D12_SUBRESOURCE_DATA> subresources)
{
   const D3D12_RESOURCE_DESC desc = texture->GetDesc();
   const UINT count = UINT(subresources.size());
   std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
   std::vector<UINT> rows(count);
   std::vector<UINT64> row_sizes(count);
   UINT64 total = 0;
   device->GetCopyableFootprints(&desc, 0, count, 0, footprints.data(), rows.data(), row_sizes.data(), &total);

   const D3D12_HEAP_PROPERTIES upload_heap = {D3D12_HEAP_TYPE_UPLOAD};
   const D3D12_RESOURCE_DESC buffer_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
   ComPtr<ID3D12Resource> buffer;
   HRESULT result = device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer));
   std::byte* mapped = nullptr;
   if (SUCCEEDED(result))
      result = buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
   if (FAILED(result))
      return result;
   for (UINT i = 0; i < count; i++)
   {
      const D3D12_SUBRESOURCE_FOOTPRINT& footprint = footprints[i].Footprint;
      const D3D12_SUBRESOURCE_DATA& source = subresources[i];
      for (UINT z = 0; z < footprint.Depth; z++)
      {
         for (UINT row = 0; row < rows[i]; row++)
         {
            std::byte* destination = mapped + footprints[i].Offset + (uint64_t(z) * rows[i] + row) * footprint.RowPitch;
            const auto* from = static_cast<const std::byte*>(source.pData) + z * source.SlicePitch + row * source.RowPitch;
            std::memcpy(destination, from, size_t(row_sizes[i]));
         }
      }
   }
   buffer->Unmap(0, nullptr);

   const D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_COPY};
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> command_list;
   ComPtr<ID3D12Fence> fence;
   if (FAILED(result = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
      FAILED(result = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator))) ||
      FAILED(result = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr, IID_PPV_ARGS(&command_list))) ||
      FAILED(result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
      return result;
   for (UINT i = 0; i < count; i++)
   {
      D3D12_TEXTURE_COPY_LOCATION destination = {texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      destination.SubresourceIndex = i;
      D3D12_TEXTURE_COPY_LOCATION source = {buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      source.PlacedFootprint = footprints[i];
      command_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
   }
   if (FAILED(result = command_list->Close()))
      return result;
   ID3D12CommandList* command_lists[] = {command_list.Get()};
   queue->ExecuteCommandLists(1, command_lists);
   if (FAILED(result = queue->Signal(fence.Get(), 1)))
      return result;
   const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   if (!event)
      return HRESULT_FROM_WIN32(GetLastError());
   result = fence->SetEventOnCompletion(1, event);
   if (SUCCEEDED(result))
      WaitForSingleObject(event, INFINITE);
   CloseHandle(event);
   return result;
}

// A .dds file as a texture in a default heap and the view that reads all of it. In the device's creation: the files are few and
// small (a noise texture), read once per device.
LoadedDdsTexture LoadDdsTexture(ID3D12Device* device, uint32_t index)
{
   const Entry& entry = Get(index);
   const std::filesystem::path path = Textures::Find(index);
   LoadedDdsTexture texture;
   std::unique_ptr<uint8_t[]> data;
   std::vector<D3D12_SUBRESOURCE_DATA> subresources;
   bool cube = false;
   Hooks::Scope::Guard scope;
   HRESULT result = path.empty() ? HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
                                 : DirectX::LoadDDSTextureFromFile(device, path.c_str(), &texture.resource, data, subresources, 0, nullptr, &cube);
   if (SUCCEEDED(result))
      result = Upload(device, texture.resource.Get(), subresources);
   if (FAILED(result))
   {
      Log::Error("Resources: texture \"{}\" ({}) couldn't be loaded on D3D12 (0x{:08X})", entry.name, entry.file, uint32_t(result));
      return {};
   }
   const D3D12_RESOURCE_DESC desc = texture.resource->GetDesc();
   D3D12_SHADER_RESOURCE_VIEW_DESC& view = texture.srv_desc;
   view.Format = desc.Format;
   view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
   switch (desc.Dimension)
   {
   case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
      view.ViewDimension = desc.DepthOrArraySize > 1 ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
      view.Texture1DArray = {0, desc.MipLevels, 0, desc.DepthOrArraySize, 0.f};
      break;
   case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
      view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      view.Texture3D = {0, desc.MipLevels, 0.f};
      break;
   default:
      if (cube)
      {
         view.ViewDimension = desc.DepthOrArraySize > 6 ? D3D12_SRV_DIMENSION_TEXTURECUBEARRAY : D3D12_SRV_DIMENSION_TEXTURECUBE;
         view.TextureCubeArray = {0, desc.MipLevels, 0, UINT(desc.DepthOrArraySize / 6), 0.f};
      }
      else
      {
         view.ViewDimension = desc.DepthOrArraySize > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
         view.Texture2DArray = {0, desc.MipLevels, 0, desc.DepthOrArraySize, 0, 0.f};
      }
      break;
   }
   texture_count++;
   return texture;
}

// `runtime`: per register, the runtime texture of an entry there (a table that has some is written at each bind)
void WriteTable(ID3D12Device* device, const DeviceResources& device_resources, const TextureEntriesBySlot* entries, D3D12_CPU_DESCRIPTOR_HANDLE start, uint32_t increment,
   ID3D12Resource* copy_source = nullptr, const D3D12_SHADER_RESOURCE_VIEW_DESC* copy_source_desc = nullptr,
   const std::array<ID3D12Resource*, Bindings::D3D12_TEXTURE_REGISTERS>* runtime = nullptr)
{
   D3D12_SHADER_RESOURCE_VIEW_DESC null_view = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
   null_view.Texture2D.MipLevels = 1;
   Hooks::Scope::Guard scope;
   for (uint32_t i = 0; i < Bindings::D3D12_TEXTURE_REGISTERS; i++)
   {
      const D3D12_CPU_DESCRIPTOR_HANDLE handle = {start.ptr + SIZE_T(i) * increment};
      if (i == 0 && copy_source)
      {
         device->CreateShaderResourceView(copy_source, copy_source_desc, handle);
         continue;
      }
      if (runtime && (*runtime)[i])
      {
         // A typeless or depth texture (a depth tag or its copy) is read as its default typed format: its depth
         const D3D12_RESOURCE_DESC desc = (*runtime)[i]->GetDesc();
         if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
         {
            LUMA_UNIMPLEMENTED("a buffer tagged as a texture entry, bound to a Luma shader");
            device->CreateShaderResourceView(nullptr, &null_view, handle);
            continue;
         }
         const bool stencil_plane = entries && (*entries)[i] < GetCount() && Get((*entries)[i]).runtime_view == RuntimeView::Stencil &&
            (desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS || desc.Format == DXGI_FORMAT_R24G8_TYPELESS);
         if (stencil_plane)
         {
            D3D12_SHADER_RESOURCE_VIEW_DESC view = {
               desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT,
               D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
            view.Texture2D.MipLevels = 1;
            view.Texture2D.PlaneSlice = 1;
            device->CreateShaderResourceView((*runtime)[i], &view, handle);
            continue;
         }
         const bool typed = !Utils::Format::DXGI::IsTypeless(desc.Format) && !Utils::Format::DXGI::IsDepthStencil(desc.Format);
         const bool is_3d = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
         D3D12_SHADER_RESOURCE_VIEW_DESC view = {Utils::Format::DXGI::GetDefaultTyped(desc.Format),
            is_3d ? D3D12_SRV_DIMENSION_TEXTURE3D : D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
         if (is_3d)
            view.Texture3D.MipLevels = UINT(-1);
         else
            view.Texture2D.MipLevels = UINT(-1);
         device->CreateShaderResourceView((*runtime)[i], typed || (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D && !is_3d) ? nullptr : &view, handle);
         continue;
      }
      const LoadedDdsTexture* texture = entries && (*entries)[i] < device_resources.dds_textures.size() ? &device_resources.dds_textures[(*entries)[i]] : nullptr;
      if (texture && texture->resource)
         device->CreateShaderResourceView(texture->resource.Get(), &texture->srv_desc, handle);
      else
         device->CreateShaderResourceView(nullptr, &null_view, handle);
   }
}

void SetTable(ID3D12GraphicsCommandList* command_list, CommandListBindingState& bindings, bool compute, D3D12_GPU_DESCRIPTOR_HANDLE gpu)
{
   if (bindings.table_set[compute] == gpu.ptr)
      return;
   const UINT parameter = bindings.luma_parameter[compute] + Shaders::RootSignatures::D3D12::LUMA_TABLE_PARAMETER;
   Hooks::Scope::Guard scope;
   if (compute)
      command_list->SetComputeRootDescriptorTable(parameter, gpu);
   else
      command_list->SetGraphicsRootDescriptorTable(parameter, gpu);
   bindings.table_set[compute] = gpu.ptr;
}

// The layout's textures are loaded on this device: a texture the device couldn't load runs the game's shaders (D3D11's UseOriginal)
bool HasTextures(const DeviceResources& device_resources, const TextureEntriesBySlot& entries)
{
   for (const uint32_t entry : entries)
   {
      if (entry != UINT32_MAX && Get(entry).kind == Kind::Texture &&
         (entry >= device_resources.dds_textures.size() || !device_resources.dds_textures[entry].resource))
         return false;
   }
   return true;
}

// A layout with runtime textures ("fg_hudless") is written in the list's ring at each bind: they're recreated on resizes and change state
// within the frame. Each is moved to a shader resource state first (managed ones: a tagged one is the game's, in its own state). Null
// ones read zero.
bool BindRuntimeTable(ID3D12GraphicsCommandList* command_list, CommandListBindingState& bindings, bool compute, const TextureEntriesBySlot& entries)
{
   auto* device = std::get<ID3D12Device*>(bindings.target.device);
   DeviceResources& device_resources = *bindings.device_resources;
   std::array<ID3D12Resource*, Bindings::D3D12_TEXTURE_REGISTERS> runtime = {};
   std::array<ComPtr<ID3D12Resource>, Bindings::D3D12_TEXTURE_REGISTERS> pinned;
   {
      std::scoped_lock lock(device_resources.mutex);
      for (uint32_t i = 0; i < Bindings::D3D12_TEXTURE_REGISTERS; i++)
      {
         if (entries[i] == UINT32_MAX || Get(entries[i]).kind != Kind::RuntimeTexture || entries[i] >= device_resources.runtime.size())
            continue;
         const RuntimeSlot& slot = device_resources.runtime[entries[i]];
         const uint64_t name_hash = Get(entries[i]).name_hash;
         if (slot.tagged)
         {
            pinned[i] = slot.tagged;
            runtime[i] = pinned[i].Get();
            continue;
         }
         const auto key = slot.GetOwnKey(name_hash);
         if (!key)
            continue;
         const auto texture = Allocator::D3D12::ReferenceWithState(command_list, device, *key);
         if (!texture || !texture->resource)
            continue;
         runtime[i] = texture->resource;
         constexpr D3D12_RESOURCE_STATES READ = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
         const D3D12_RESOURCE_STATES state = texture->state;
         if ((state & READ) == READ)
            continue;
         D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
         barrier.Transition = {runtime[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, READ};
         Hooks::Scope::Guard scope;
         command_list->ResourceBarrier(1, &barrier);
         Allocator::D3D12::SetState(device, *key, READ, runtime[i]);
      }
   }
   const std::optional<HeapTail::D3D12::RingRange> range = HeapTail::D3D12::AllocateRing(command_list, bindings.heap, Bindings::D3D12_TEXTURE_REGISTERS);
   if (!range)
      return false;
   WriteTable(device, device_resources, &entries, range->cpu, range->increment, nullptr, nullptr, &runtime);
   view_tables++;
   SetTable(command_list, bindings, compute, range->gpu);
   return true;
}

bool BindTable(ID3D12GraphicsCommandList* command_list, CommandListBindingState& bindings, bool compute, uint32_t table)
{
   if (table == NO_TABLE)
      return true;
   if (table >= table_count.load(std::memory_order_acquire) || !bindings.luma_table[compute] || !bindings.heap)
      return false;
   const TextureEntriesBySlot& entries = tables[table];
   if (!HasTextures(*bindings.device_resources, entries))
      return false;
   if (table >= FIXED_TABLES || std::ranges::any_of(entries, [](uint32_t entry) { return entry != UINT32_MAX && Get(entry).kind == Kind::RuntimeTexture; }))
      return BindRuntimeTable(command_list, bindings, compute, entries);
   auto* device = std::get<ID3D12Device*>(bindings.target.device);
   const D3D12_GPU_DESCRIPTOR_HANDLE gpu = HeapTail::D3D12::GetRange(bindings.heap, table * Bindings::D3D12_TEXTURE_REGISTERS, Bindings::D3D12_TEXTURE_REGISTERS, table,
      [&](D3D12_CPU_DESCRIPTOR_HANDLE start, uint32_t increment) { WriteTable(device, *bindings.device_resources, &entries, start, increment); });
   if (!gpu.ptr)
      return false;
   SetTable(command_list, bindings, compute, gpu);
   return true;
}

bool VisibilityMatches(D3D12_SHADER_VISIBILITY visibility, ShaderStage stage)
{
   if (visibility == D3D12_SHADER_VISIBILITY_ALL)
      return true;
   switch (stage)
   {
   case ShaderStage::Vertex: return visibility == D3D12_SHADER_VISIBILITY_VERTEX;
   case ShaderStage::Hull: return visibility == D3D12_SHADER_VISIBILITY_HULL;
   case ShaderStage::Domain: return visibility == D3D12_SHADER_VISIBILITY_DOMAIN;
   case ShaderStage::Geometry: return visibility == D3D12_SHADER_VISIBILITY_GEOMETRY;
   case ShaderStage::Pixel: return visibility == D3D12_SHADER_VISIBILITY_PIXEL;
   case ShaderStage::Compute: return true;
   }
   return false;
}

const Shaders::Database::Shader* GetStageShader(ID3D12GraphicsCommandList* command_list, ShaderStage stage)
{
   const Shaders::Database::D3D12::Pipeline* const tracked = Shaders::Variants::D3D12::GetBoundPipeline(command_list).tracked;
   return tracked ? tracked->shaders[size_t(stage)] : nullptr;
}

bool IsSlotDeclared(const Shaders::Database::Shader* shader, D3D12_DESCRIPTOR_RANGE_TYPE type, uint32_t space, uint32_t slot)
{
   if (!shader || !shader->declared.found || space != 0)
      return true;
   switch (type)
   {
   case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: return shader->declared.HasSRV(slot);
   case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: return shader->declared.HasUAV(slot);
   case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: return shader->declared.HasCBV(slot);
   default: return true;
   }
}

ComPtr<ID3D12Resource> ResolveActiveResource(ComPtr<ID3D12Resource> resource)
{
   if (!resource)
      return nullptr;
   if (Mirrors::IsSwapping())
   {
      if (ID3D12Resource* mirror = Mirrors::FindMirror(resource.Get()))
         return mirror;
   }
   return resource;
}

ComPtr<ID3D12Resource> ResolveLiveResource(const Descriptors::D3D12::Descriptor& desc)
{
   if (!desc.resource)
      return nullptr;
   const std::optional<Descriptors::D3D12::LiveResource> live = Descriptors::D3D12::AcquireResource(desc.resource, desc.resource_id);
   if (!live || !live->resource)
      return nullptr;
   return ResolveActiveResource(live->resource);
}

// The descriptors of `type` in a bound table that the shader declares
template <typename Visit>
void VisitTable(const Shaders::Database::D3D12::RootParameter& parameter, const RootArg& arg, const Shaders::Database::Shader* shader, D3D12_DESCRIPTOR_RANGE_TYPE type,
   Visit&& visit)
{
   using Slots = Shaders::Database::DeclaredSlots;
   if (parameter.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || arg.kind != RootArg::Kind::Table || arg.value == 0)
      return;
   const bool srv = type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
   const uint32_t slot_count = srv ? Slots::SRV_COUNT : Slots::UAV_COUNT;
   const Descriptors::D3D12::Kind kind = srv ? Descriptors::D3D12::Kind::ShaderResource : Descriptors::D3D12::Kind::UnorderedAccess;
   for (const D3D12_DESCRIPTOR_RANGE& range : parameter.ranges)
   {
      if (range.RangeType != type || range.RegisterSpace != 0)
         continue;
      for (uint32_t slot = range.BaseShaderRegister; slot < slot_count && slot - range.BaseShaderRegister < range.NumDescriptors; slot++)
      {
         if (!IsSlotDeclared(shader, type, 0, slot))
            continue;
         const std::optional<Descriptors::D3D12::Descriptor> desc =
            Descriptors::D3D12::Read({arg.value}, range.OffsetInDescriptorsFromTableStart + (slot - range.BaseShaderRegister));
         if (desc && desc->kind == kind && desc->resource)
            visit(slot, *desc);
      }
   }
}

// The table bound at `parameter` in the bound heap's Luma ring, with the views in use now, and `replacement` at `replaced`. Null when it
// can't be cloned.
D3D12_GPU_DESCRIPTOR_HANDLE CloneTable(ID3D12GraphicsCommandList* command_list, const CommandListBindingState& bindings, ShaderStage stage, size_t parameter,
   uint32_t replaced = UINT32_MAX, D3D12_CPU_DESCRIPTOR_HANDLE replacement = {})
{
   auto* const* device_ptr = std::get_if<ID3D12Device*>(&bindings.target.device);
   if (!device_ptr || !*device_ptr || !bindings.heap)
      return {};
   ID3D12Device* const device = *device_ptr;
   const bool compute = stage == ShaderStage::Compute;
   const Shaders::Database::Shader* shader = GetStageShader(command_list, stage);
   const auto& ranges = bindings.root_layouts[compute]->parameters[parameter].ranges;
   const D3D12_GPU_DESCRIPTOR_HANDLE table = {bindings.root_args[compute][parameter].value};
   uint32_t total_count = 0;
   for (const D3D12_DESCRIPTOR_RANGE& range : ranges)
   {
      if (range.NumDescriptors == UINT_MAX)
         return {};
      total_count = std::max(total_count, range.OffsetInDescriptorsFromTableStart + range.NumDescriptors);
   }
   if (total_count == 0 || total_count > HeapTail::D3D12::RING_BLOCK_SIZE)
      return {};
   const std::optional<HeapTail::D3D12::RingRange> ring = HeapTail::D3D12::AllocateRing(command_list, bindings.heap, total_count);
   if (!ring)
      return {};
   D3D12_SHADER_RESOURCE_VIEW_DESC null_srv = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
   null_srv.Texture2D.MipLevels = 1;
   const D3D12_UNORDERED_ACCESS_VIEW_DESC null_uav = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
   Hooks::Scope::Guard scope;
   for (uint32_t i = 0; i < total_count; i++)
   {
      const D3D12_CPU_DESCRIPTOR_HANDLE dst = {ring->cpu.ptr + SIZE_T(i) * ring->increment};
      if (i == replaced)
      {
         device->CopyDescriptorsSimple(1, dst, replacement, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
         continue;
      }
      D3D12_DESCRIPTOR_RANGE_TYPE range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      uint32_t range_space = 0;
      uint32_t range_reg = i;
      for (const D3D12_DESCRIPTOR_RANGE& range : ranges)
      {
         if (i >= range.OffsetInDescriptorsFromTableStart && i < range.OffsetInDescriptorsFromTableStart + range.NumDescriptors)
         {
            range_type = range.RangeType;
            range_space = range.RegisterSpace;
            range_reg = range.BaseShaderRegister + (i - range.OffsetInDescriptorsFromTableStart);
            break;
         }
      }
      using Kind = Descriptors::D3D12::Kind;
      const std::optional<Descriptors::D3D12::Descriptor> desc =
         IsSlotDeclared(shader, range_type, range_space, range_reg) ? Descriptors::D3D12::Read(table, i) : std::nullopt;
      const std::optional<Descriptors::D3D12::LiveResource> live =
         desc && desc->resource ? Descriptors::D3D12::AcquireResource(desc->resource, desc->resource_id) : std::nullopt;
      if (desc && desc->kind == Kind::ConstantBuffer)
         device->CreateConstantBufferView(desc->has_desc ? &desc->desc.constant_buffer : nullptr, dst);
      else if (live && live->resource && (desc->kind == Kind::ShaderResource || desc->kind == Kind::UnorderedAccess))
         Mirrors::D3D12::WriteActiveView(device, dst,
            desc->kind == Kind::ShaderResource ? Mirrors::D3D12::ViewKind::ShaderResource : Mirrors::D3D12::ViewKind::UnorderedAccess, live->resource.Get(),
            desc->has_desc ? &desc->desc : nullptr);
      else if (range_type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV)
         device->CreateConstantBufferView(nullptr, dst);
      else if (range_type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV)
         device->CreateUnorderedAccessView(nullptr, nullptr, &null_uav, dst);
      else
         device->CreateShaderResourceView(nullptr, &null_srv, dst);
   }
   return ring->gpu;
}

ComPtr<ID3D12Resource> FindBoundDSV(ID3D12GraphicsCommandList* command_list)
{
   const CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings || !bindings->has_dsv)
      return nullptr;
   D3D12_CPU_DESCRIPTOR_HANDLE handle = bindings->dsv;
   if (const D3D12_CPU_DESCRIPTOR_HANDLE original = Mirrors::D3D12::FindOriginalHandle(handle); original.ptr != 0)
      handle = original;
   if (const std::optional<Descriptors::D3D12::Descriptor> desc = Descriptors::D3D12::Read(handle);
      desc && desc->kind == Descriptors::D3D12::Kind::DepthStencil && desc->resource)
      return ResolveLiveResource(*desc);
   return nullptr;
}

// The entry's own texture as `source` is now, in COMMON after (any reader promotes it to a read state, on any queue)
bool CopyTag(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, DeviceResources& device_resources, const Entry& entry, ID3D12Resource* source, D3D12_RESOURCE_STATES state)
{
   const uint64_t key = CopyKey(entry.name_hash);
   const D3D12_RESOURCE_DESC source_desc = source->GetDesc();
   if (source_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || source_desc.SampleDesc.Count != 1)
   {
      LUMA_UNIMPLEMENTED("a copy tag of a texture that isn't 2D or has samples");
      return false;
   }
   // A depth format can't be a texture without depth stencil use: its family's typeless one, which copies the same
   const DXGI_FORMAT format = Utils::Format::DXGI::IsDepthStencil(source_desc.Format) && !Utils::Format::DXGI::IsTypeless(source_desc.Format)
      ? Utils::Format::DXGI::GetTypeless(source_desc.Format)
      : source_desc.Format;
   // Serialize replacement with FindResource until the list retains this allocation.
   std::unique_lock lock(device_resources.mutex);
   if (device_resources.released)
      return false;
   const std::optional<Allocator::D3D12::Texture> copy = Allocator::D3D12::Acquire(device, key,
      {.name = entry.name,
         .width = uint32_t(source_desc.Width),
         .height = source_desc.Height,
         .format = format,
         .usage = Allocator::Usage::ShaderRead,
         .invalidation = entry.invalidation & Invalidation::SwapchainResize},
      D3D12_RESOURCE_STATE_COMMON);
   if (!copy)
      return false;
   const auto retained = Allocator::D3D12::ReferenceWithState(command_list, device, key, copy->resource);
   lock.unlock();
   if (!retained || !retained->resource)
      return false;
   ID3D12Resource* const destination = retained->resource;
   const D3D12_RESOURCE_STATES destination_state = retained->state;
   std::array<D3D12_RESOURCE_BARRIER, 2> barriers;
   uint32_t count = 0;
   const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
      if (before != after)
         barriers[count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};
   };
   Hooks::Scope::Guard scope;
   transition(source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
   transition(destination, destination_state, D3D12_RESOURCE_STATE_COPY_DEST);
   if (count)
      command_list->ResourceBarrier(count, barriers.data());
   if (source_desc.MipLevels == 1 && source_desc.DepthOrArraySize == 1)
      command_list->CopyResource(destination, source);
   else
   {
      const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = destination, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
      const D3D12_TEXTURE_COPY_LOCATION from = {.pResource = source, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
      command_list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
   }
   count = 0;
   transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
   transition(destination, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
   command_list->ResourceBarrier(count, barriers.data());
   Allocator::D3D12::SetState(device, key, D3D12_RESOURCE_STATE_COMMON, destination);
   return true;
}

D3D12_RESOURCE_STATES GetShaderReadState(ShaderStage stage)
{
   return stage == ShaderStage::Pixel ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
}

ID3D12Resource* TagFound(ID3D12GraphicsCommandList* command_list, uint64_t name_hash, ID3D12Resource* resource, D3D12_RESOURCE_STATES state, Tag tag)
{
   if (resource)
      TagResource(command_list, name_hash, resource, state, tag);
   return resource;
}

D3D12::Texture ToTexture(const Allocator::D3D12::Texture& texture)
{
   return {.resource = texture.resource, .srv = texture.srv, .rtv = texture.rtv, .uav = texture.uav, .dsv = texture.dsv, .state = texture.state, .created = texture.created};
}

} // namespace

// ---- Lifecycle and table registration ----

uint32_t D3D12::RegisterTable(const TextureEntriesBySlot& entries)
{
   std::scoped_lock lock(tables_mutex);
   const uint32_t count = table_count.load(std::memory_order_relaxed);
   for (uint32_t i = 0; i < count; i++)
   {
      if (tables[i] == entries)
         return i;
   }
   if (count == MAX_TABLES)
   {
      ASSERT_ONCE_MSG(false, "Too many registered texture table layouts");
      Log::Error("D3D12: more than {} layouts of Luma's texture table: patches with another one run the game's shaders", MAX_TABLES);
      return NO_TABLE;
   }
   tables[count] = entries;
   table_count.store(count + 1, std::memory_order_release);
   return count;
}

void CreateDeviceObjects(ID3D12Device* device)
{
   DeviceResources* device_resources = Hooks::Lifetime::SetState<DeviceResources>(device);
   if (!device_resources)
      return;
   device_resources->dds_textures.resize(GetCount());
   device_resources->runtime.resize(GetCount());
   for (uint32_t index = 0; index < GetCount(); index++)
   {
      if (Get(index).kind == Kind::Texture)
         device_resources->dds_textures[index] = LoadDdsTexture(device, index);
   }
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   if (DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device))
   {
      std::scoped_lock lock(device_resources->mutex);
      device_resources->chunk.reset();
      device_resources->released = true;
      // The game released the device: no list of it runs any more. The views in the heaps' tails go with the heaps.
      for (LoadedDdsTexture& texture : device_resources->dds_textures)
      {
         texture_count -= texture.resource != nullptr;
         texture.resource.Reset();
      }
      for (RuntimeSlot& slot : device_resources->runtime)
         slot.tagged.Reset();
   }
}

void Invalidate(ID3D12Device* device, Invalidation reason)
{
   if (reason == Invalidation::None)
      return;
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   if (!device_resources)
   {
      Allocator::D3D12::Invalidate(device, reason);
      return;
   }
   std::scoped_lock lock(device_resources->mutex);
   // Luma's textures, every module's, the database's entries among them (their description carries the entry's invalidation)
   Allocator::D3D12::Invalidate(device, reason);
   for (uint32_t index = 0; index < device_resources->runtime.size(); index++)
   {
      if (Get(index).kind == Kind::RuntimeTexture && HasInvalidation(Get(index).invalidation, reason))
         device_resources->runtime[index].tagged.Reset();
   }
}

// ---- Command-list tracking and restore ----

void D3D12::SetRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings)
      return;
   const Shaders::Database::D3D12::RootLayout* layout = Shaders::Database::D3D12::FindRootLayout(root_signature);
   // Rebinding the same signature preserves its arguments, including partial constant updates.
   if (bindings->root_signatures[compute] != root_signature)
   {
      bindings->root_args[compute].clear();
      if (compute)
      {
         bindings->compute_constants.clear();
         bindings->compute_clones.clear();
      }
   }
   bindings->root_signatures[compute] = root_signature;
   bindings->root_layouts[compute] = layout;
   bindings->luma_parameter[compute] = layout ? layout->luma_parameter : UINT32_MAX;
   bindings->luma_table[compute] = layout && layout->luma_table;
   bindings->set[compute] = {};
   bindings->table_set[compute] = 0;
}

void D3D12::SetPipelineState(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState* pipeline)
{
   if (CommandListBindingState* bindings = GetCommandListBindings(command_list))
      bindings->pipeline = pipeline;
}

void D3D12::SetRootTable(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings)
      return;
   auto& args = bindings->root_args[compute];
   if (index >= args.size())
      args.resize(size_t(index) + 1);
   args[index] = {RootArg::Kind::Table, table.ptr};
}

void D3D12::SetComputeConstants(ID3D12GraphicsCommandList* command_list, UINT index, UINT count, const void* values, UINT offset)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings || !values || !count || index >= 64 || offset >= 64 || count > 64 - offset)
      return;
   auto& slots = bindings->compute_constants;
   if (index >= slots.size())
      slots.resize(size_t(index) + 1);
   auto& slot = slots[index];
   if (slot.size() < offset + count)
      slot.resize(offset + count);
   std::memcpy(slot.data() + offset, values, count * sizeof(UINT));
}

void D3D12::SetRootDescriptor(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings)
      return;
   auto& args = bindings->root_args[compute];
   if (index >= args.size())
      args.resize(size_t(index) + 1);
   args[index] = {RootArg::Kind::Descriptor, address};
}

void D3D12::SetRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings)
      return;
   bindings->rtv_count = std::min<UINT>(count, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
   bindings->rtv_single_range = single_range != FALSE;
   bindings->rtvs = {};
   if (render_targets && bindings->rtv_count > 0)
   {
      if (bindings->rtv_single_range)
      {
         auto* const* device = std::get_if<ID3D12Device*>(&bindings->target.device);
         const UINT increment = device && *device ? (*device)->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV) : 0;
         for (UINT i = 0; i < bindings->rtv_count; i++)
            bindings->rtvs[i] = {render_targets[0].ptr + SIZE_T(i) * increment};
      }
      else
      {
         for (UINT i = 0; i < bindings->rtv_count; i++)
            bindings->rtvs[i] = render_targets[i];
      }
   }
   bindings->has_dsv = depth_stencil != nullptr;
   bindings->dsv = depth_stencil ? *depth_stencil : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

void D3D12::ForgetList(ID3D12GraphicsCommandList* command_list)
{
   if (CommandListBindingState* bindings = GetCommandListBindings(command_list))
   {
      // A list starts empty, as a D3D11 command list boundary
      for (Database::Upload& upload : bindings->uploads)
         upload.done = false;
      bindings->addresses = {};
      bindings->luma_parameter = {UINT32_MAX, UINT32_MAX};
      bindings->set = {};
      bindings->luma_table = {};
      bindings->table_set = {};
      bindings->heap = nullptr;
      bindings->bound_heaps = {};
      bindings->bound_heap_count = 0;
      bindings->root_signatures = {};
      bindings->root_layouts = {};
      bindings->root_args[0].clear();
      bindings->root_args[1].clear();
      bindings->compute_constants.clear();
      bindings->compute_clones.clear();
      bindings->pipeline = nullptr;
      bindings->rtvs = {};
      bindings->rtv_count = 0;
      bindings->rtv_single_range = false;
      bindings->has_dsv = false;
      bindings->dsv = {};
      // Its ring descriptors are the queues' to free (HeapTail::D3D12::ForgetList)
      bindings->copy_source = nullptr;
      bindings->copy_source_desc.reset();
      bindings->copy_table_heap = nullptr;
      bindings->copy_table = {};
   }
}

void D3D12::SetDescriptorHeaps(ID3D12GraphicsCommandList* command_list, UINT count, ID3D12DescriptorHeap* const* heaps)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings)
      return;
   // A heap switch invalidates the previous descriptor tables. Replaying a stale handle
   // after an injected dispatch would point outside the restored heap.
   const auto previous_heaps = bindings->bound_heaps;
   bindings->table_set = {};
   bindings->heap = nullptr;
   bindings->bound_heaps = {};
   bindings->bound_heap_count = 0;
   for (UINT i = 0; heaps && i < count; i++)
   {
      if (heaps[i])
      {
         if (bindings->bound_heap_count < bindings->bound_heaps.size())
            bindings->bound_heaps[bindings->bound_heap_count++] = heaps[i];
         if (HeapTail::D3D12::GetGameSize(heaps[i]))
            bindings->heap = heaps[i];
      }
   }
   if (previous_heaps != bindings->bound_heaps)
   {
      for (auto& args : bindings->root_args)
         for (RootArg& arg : args)
            if (arg.kind == RootArg::Kind::Table)
               arg = {};
      bindings->compute_clones.clear();
   }
}

void D3D12::NamePipeline(ID3D12PipelineState* pipeline, uint64_t name_hash)
{
   const std::string_view name = GetName(name_hash);
   if (pipeline && !name.empty())
      pipeline->SetName(std::wstring(name.begin(), name.end()).c_str());
}

void D3D12::SetPassRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings)
      return;
   const Shaders::Database::D3D12::RootLayout* layout = Shaders::Database::D3D12::FindRootLayout(root_signature);
   bindings->luma_parameter[compute] = layout ? layout->luma_parameter : UINT32_MAX;
   bindings->luma_table[compute] = layout && layout->luma_table;
   bindings->set[compute] = {};
   bindings->table_set[compute] = 0;
}

void D3D12::RestoreListState(ID3D12GraphicsCommandList* command_list)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings)
      return;
   Hooks::Scope::Guard scope;
   command_list->SetDescriptorHeaps(bindings->bound_heap_count, bindings->bound_heaps.data());
   for (int compute = 0; compute < 2; compute++)
   {
      const Shaders::Database::D3D12::RootLayout* game_layout = bindings->root_layouts[compute];
      bindings->luma_parameter[compute] = game_layout ? game_layout->luma_parameter : UINT32_MAX;
      bindings->luma_table[compute] = game_layout && game_layout->luma_table;
      if (!bindings->root_signatures[compute])
         continue;
      if (compute)
      {
         command_list->SetComputeRootSignature(bindings->root_signatures[compute]);
         for (UINT i = 0; i < bindings->compute_constants.size(); ++i)
         {
            const auto& slot = bindings->compute_constants[i];
            if (!slot.empty())
               command_list->SetComputeRoot32BitConstants(i, UINT(slot.size()), slot.data(), 0);
         }
      }
      else
         command_list->SetGraphicsRootSignature(bindings->root_signatures[compute]);
      const Shaders::Database::D3D12::RootLayout* layout = bindings->root_layouts[compute];
      const auto& args = bindings->root_args[compute];
      for (UINT i = 0; i < args.size(); i++)
      {
         if (args[i].kind == RootArg::Kind::Table && args[i].value != 0)
         {
            if (compute)
               command_list->SetComputeRootDescriptorTable(i, {args[i].value});
            else
               command_list->SetGraphicsRootDescriptorTable(i, {args[i].value});
         }
         else if (args[i].kind == RootArg::Kind::Descriptor && args[i].value != 0 && layout && i < layout->parameters.size())
         {
            const D3D12_ROOT_PARAMETER_TYPE type = layout->parameters[i].type;
            if (type == D3D12_ROOT_PARAMETER_TYPE_CBV)
               compute ? command_list->SetComputeRootConstantBufferView(i, args[i].value) : command_list->SetGraphicsRootConstantBufferView(i, args[i].value);
            else if (type == D3D12_ROOT_PARAMETER_TYPE_SRV)
               compute ? command_list->SetComputeRootShaderResourceView(i, args[i].value) : command_list->SetGraphicsRootShaderResourceView(i, args[i].value);
            else if (type == D3D12_ROOT_PARAMETER_TYPE_UAV)
               compute ? command_list->SetComputeRootUnorderedAccessView(i, args[i].value) : command_list->SetGraphicsRootUnorderedAccessView(i, args[i].value);
         }
      }
   }
   bindings->set = {};
   bindings->table_set = {};
   if (bindings->pipeline)
      command_list->SetPipelineState(bindings->pipeline);
   if (bindings->rtv_count > 0 || bindings->has_dsv)
      command_list->OMSetRenderTargets(bindings->rtv_count, bindings->rtv_count > 0 ? bindings->rtvs.data() : nullptr, FALSE, bindings->has_dsv ? &bindings->dsv : nullptr);
}

ID3D12DescriptorHeap* D3D12::GetBoundHeap(ID3D12GraphicsCommandList* command_list)
{
   const CommandListBindingState* bindings = GetCommandListBindings(command_list);
   return bindings ? bindings->heap : nullptr;
}

std::optional<D3D12::BoundSRV> D3D12::FindBoundSRV(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot)
{
   const CommandListBindingState* bindings = GetCommandListBindings(command_list);
   const bool compute = stage == ShaderStage::Compute;
   if (!bindings || !bindings->root_layouts[compute])
      return std::nullopt;
   if (const Shaders::Database::Shader* shader = GetStageShader(command_list, stage); shader && !shader->declared.HasSRV(slot))
      return std::nullopt;
   const auto& params = bindings->root_layouts[compute]->parameters;
   const auto& args = bindings->root_args[compute];
   for (size_t p = 0; p < params.size() && p < args.size(); p++)
   {
      const auto& param = params[p];
      if (!VisibilityMatches(param.visibility, stage))
         continue;
      if (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV && param.space == 0 && param.shader_register == slot && args[p].kind == RootArg::Kind::Descriptor)
      {
         if (const std::optional<Descriptors::D3D12::LiveResource> live = Descriptors::D3D12::AcquireBuffer(args[p].value))
            return BoundSRV{.resource = ResolveActiveResource(live->resource)};
      }
      if (param.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && args[p].kind == RootArg::Kind::Table && args[p].value != 0)
      {
         for (const auto& range : param.ranges)
         {
            if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.RegisterSpace != 0)
               continue;
            if (slot >= range.BaseShaderRegister && (range.NumDescriptors == UINT_MAX || slot < range.BaseShaderRegister + range.NumDescriptors))
            {
               const uint32_t descriptor_index = range.OffsetInDescriptorsFromTableStart + (slot - range.BaseShaderRegister);
               if (const std::optional<Descriptors::D3D12::Descriptor> desc = Descriptors::D3D12::Read({args[p].value}, descriptor_index);
                  desc && desc->kind == Descriptors::D3D12::Kind::ShaderResource && desc->resource)
               {
                  ComPtr<ID3D12Resource> active = ResolveLiveResource(*desc);
                  if (!active)
                     return std::nullopt;
                  std::optional<D3D12_SHADER_RESOURCE_VIEW_DESC> srv_desc;
                  if (active.Get() == desc->resource && desc->has_desc)
                     srv_desc = desc->desc.shader_resource;
                  return BoundSRV{.resource = std::move(active), .desc = srv_desc};
               }
            }
         }
      }
   }
   return std::nullopt;
}

ComPtr<ID3D12Resource> D3D12::FindBoundRTV(ID3D12GraphicsCommandList* command_list, UINT slot)
{
   const CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings || slot >= bindings->rtv_count)
      return nullptr;
   D3D12_CPU_DESCRIPTOR_HANDLE handle = bindings->rtvs[slot];
   if (const D3D12_CPU_DESCRIPTOR_HANDLE original = Mirrors::D3D12::FindOriginalHandle(handle); original.ptr != 0)
      handle = original;
   if (const std::optional<Descriptors::D3D12::Descriptor> desc = Descriptors::D3D12::Read(handle);
      desc && desc->kind == Descriptors::D3D12::Kind::RenderTarget && desc->resource)
      return ResolveLiveResource(*desc);
   return nullptr;
}

ComPtr<ID3D12Resource> D3D12::FindBoundUAV(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot)
{
   const CommandListBindingState* bindings = GetCommandListBindings(command_list);
   const bool compute = stage == ShaderStage::Compute;
   if (!bindings || !bindings->root_layouts[compute])
      return nullptr;
   if (const Shaders::Database::Shader* shader = GetStageShader(command_list, stage); shader && !shader->declared.HasUAV(slot))
      return nullptr;
   const auto& params = bindings->root_layouts[compute]->parameters;
   const auto& args = bindings->root_args[compute];
   for (size_t p = 0; p < params.size() && p < args.size(); p++)
   {
      const auto& param = params[p];
      if (!VisibilityMatches(param.visibility, stage))
         continue;
      if (param.type == D3D12_ROOT_PARAMETER_TYPE_UAV && param.space == 0 && param.shader_register == slot && args[p].kind == RootArg::Kind::Descriptor)
      {
         if (const std::optional<Descriptors::D3D12::LiveResource> live = Descriptors::D3D12::AcquireBuffer(args[p].value))
            return ResolveActiveResource(live->resource);
      }
      if (param.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && args[p].kind == RootArg::Kind::Table && args[p].value != 0)
      {
         for (const auto& range : param.ranges)
         {
            if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_UAV || range.RegisterSpace != 0)
               continue;
            if (slot >= range.BaseShaderRegister && (range.NumDescriptors == UINT_MAX || slot < range.BaseShaderRegister + range.NumDescriptors))
            {
               const uint32_t descriptor_index = range.OffsetInDescriptorsFromTableStart + (slot - range.BaseShaderRegister);
               if (const std::optional<Descriptors::D3D12::Descriptor> desc = Descriptors::D3D12::Read({args[p].value}, descriptor_index);
                  desc && desc->kind == Descriptors::D3D12::Kind::UnorderedAccess && desc->resource)
                  return ResolveLiveResource(*desc);
            }
         }
      }
   }
   return nullptr;
}

void D3D12::ForEachBoundTexture(ID3D12GraphicsCommandList* command_list, ShaderStage stage, D3D12_DESCRIPTOR_RANGE_TYPE type,
   const std::function<void(UINT slot, ID3D12Resource* resource)>& visit)
{
   const CommandListBindingState* bindings = GetCommandListBindings(command_list);
   const bool compute = stage == ShaderStage::Compute;
   if (!bindings || !bindings->root_layouts[compute])
      return;
   const Shaders::Database::Shader* shader = GetStageShader(command_list, stage);
   const auto& params = bindings->root_layouts[compute]->parameters;
   const auto& args = bindings->root_args[compute];
   for (size_t p = 0; p < params.size() && p < args.size(); p++)
   {
      if (!VisibilityMatches(params[p].visibility, stage))
         continue;
      VisitTable(params[p], args[p], shader, type, [&](UINT slot, const Descriptors::D3D12::Descriptor& desc) {
         const std::optional<Descriptors::D3D12::LiveResource> live = Descriptors::D3D12::AcquireResource(desc.resource, desc.resource_id);
         if (live && live->resource && live->info.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
            visit(slot, live->resource.Get());
      });
   }
}

std::optional<D3D12::BoundCBuffer> D3D12::FindBoundCBuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot)
{
   const CommandListBindingState* bindings = GetCommandListBindings(command_list);
   const bool compute = stage == ShaderStage::Compute;
   if (!bindings || !bindings->root_layouts[compute])
      return std::nullopt;
   if (const Shaders::Database::Shader* shader = GetStageShader(command_list, stage); shader && !shader->declared.HasCBV(slot))
      return std::nullopt;
   const auto& params = bindings->root_layouts[compute]->parameters;
   const auto& args = bindings->root_args[compute];
   for (size_t p = 0; p < params.size() && p < args.size(); p++)
   {
      const auto& param = params[p];
      if (!VisibilityMatches(param.visibility, stage))
         continue;
      D3D12_GPU_VIRTUAL_ADDRESS address = 0;
      uint32_t size = 0;
      if (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV && param.space == 0 && param.shader_register == slot && args[p].kind == RootArg::Kind::Descriptor &&
         args[p].value != 0)
      {
         address = args[p].value;
      }
      else if (param.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && args[p].kind == RootArg::Kind::Table && args[p].value != 0)
      {
         for (const auto& range : param.ranges)
         {
            if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_CBV || range.RegisterSpace != 0)
               continue;
            if (slot >= range.BaseShaderRegister && (range.NumDescriptors == UINT_MAX || slot < range.BaseShaderRegister + range.NumDescriptors))
            {
               const uint32_t descriptor_index = range.OffsetInDescriptorsFromTableStart + (slot - range.BaseShaderRegister);
               if (const std::optional<Descriptors::D3D12::Descriptor> desc = Descriptors::D3D12::Read({args[p].value}, descriptor_index);
                  desc && desc->kind == Descriptors::D3D12::Kind::ConstantBuffer && desc->has_desc && desc->desc.constant_buffer.BufferLocation != 0)
               {
                  address = desc->desc.constant_buffer.BufferLocation;
                  size = desc->desc.constant_buffer.SizeInBytes;
                  break;
               }
            }
         }
      }
      if (!address)
         continue;
      BoundCBuffer result{.address = address, .size = size};
      if (const std::optional<Descriptors::D3D12::LiveResource> live = Descriptors::D3D12::AcquireBuffer(address); live && address >= live->info.address)
      {
         const uint64_t offset = address - live->info.address;
         const uint64_t remaining = offset <= live->info.desc.Width ? live->info.desc.Width - offset : 0;
         result.resource = live->resource;
         result.offset = offset;
         result.mapped = live->info.mapped ? live->info.mapped + offset : nullptr;
         if (result.size == 0)
            result.size = uint32_t(std::min<uint64_t>(remaining, UINT32_MAX));
         else
            result.size = uint32_t(std::min<uint64_t>(result.size, remaining));
      }
      return result;
   }
   return std::nullopt;
}

size_t D3D12::ReadBoundCBuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, std::span<std::byte> destination, bool allow_partial)
{
   if (!command_list || destination.empty())
      return 0;
   const std::optional<BoundCBuffer> bound = FindBoundCBuffer(command_list, stage, slot);
   if (!bound || !bound->mapped || bound->size == 0)
      return 0;
   if (!allow_partial && bound->size < destination.size())
      return 0;
   const size_t bytes = std::min<size_t>(destination.size(), bound->size);
   std::memcpy(destination.data(), bound->mapped, bytes);
   return bytes;
}

bool D3D12::OverrideBoundSRV(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE replacement_srv)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   const bool compute = stage == ShaderStage::Compute;
   if (!bindings || !bindings->heap || !bindings->root_layouts[compute] || replacement_srv.ptr == 0)
      return false;
   const Shaders::Database::Shader* shader = GetStageShader(command_list, stage);
   if (shader && !shader->declared.HasSRV(slot))
      return false;
   const auto& params = bindings->root_layouts[compute]->parameters;
   const auto& args = bindings->root_args[compute];
   for (size_t p = 0; p < params.size() && p < args.size(); p++)
   {
      const auto& param = params[p];
      if (!VisibilityMatches(param.visibility, stage) || param.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
         args[p].kind != RootArg::Kind::Table || args[p].value == 0)
         continue;
      std::optional<uint32_t> target_index;
      for (const auto& range : param.ranges)
      {
         if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.RegisterSpace != 0)
            continue;
         if (slot >= range.BaseShaderRegister && (range.NumDescriptors == UINT_MAX || slot < range.BaseShaderRegister + range.NumDescriptors))
         {
            target_index = range.OffsetInDescriptorsFromTableStart + (slot - range.BaseShaderRegister);
            break;
         }
      }
      if (!target_index)
         continue;
      const D3D12_GPU_DESCRIPTOR_HANDLE clone = CloneTable(command_list, *bindings, stage, p, *target_index, replacement_srv);
      if (!clone.ptr)
         return false;
      Hooks::Scope::Guard scope;
      if (compute)
         command_list->SetComputeRootDescriptorTable(UINT(p), clone);
      else
         command_list->SetGraphicsRootDescriptorTable(UINT(p), clone);
      return true;
   }
   return false;
}

bool D3D12::SwapUnorderedAccessTables(ID3D12GraphicsCommandList* command_list, uint64_t window, std::span<ID3D12Resource* const> written)
{
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings || !bindings->root_layouts[1])
      return written.empty();
   if (written.empty() && bindings->compute_clones.empty())
      return true;
   const Shaders::Database::Shader* shader = GetStageShader(command_list, ShaderStage::Compute);
   const auto& params = bindings->root_layouts[1]->parameters;
   const auto& args = bindings->root_args[1];
   std::vector<TableClone> clones = bindings->compute_clones;
   clones.resize(std::min(params.size(), args.size()));
   for (size_t p = 0; p < clones.size(); p++)
   {
      bool writes = false;
      if (!written.empty())
         VisitTable(params[p], args[p], shader, D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
            [&](UINT, const Descriptors::D3D12::Descriptor& desc) { writes |= std::ranges::find(written, desc.resource) != written.end(); });
      if (writes)
      {
         clones[p] = {args[p].value, window, CloneTable(command_list, *bindings, ShaderStage::Compute, p)};
         if (!clones[p].table.ptr)
            return false;
      }
   }
   Hooks::Scope::Guard scope;
   bool any = false;
   for (size_t p = 0; p < clones.size(); p++)
   {
      if (!clones[p].game)
         continue;
      const bool bound = args[p].kind == RootArg::Kind::Table && args[p].value == clones[p].game;
      const bool usable = clones[p].window == window;
      if (bound)
         command_list->SetComputeRootDescriptorTable(UINT(p), usable ? clones[p].table : D3D12_GPU_DESCRIPTOR_HANDLE{args[p].value});
      if (!usable)
         clones[p] = {};
      any |= usable;
   }
   if (!any)
      clones.clear();
   bindings->compute_clones = std::move(clones);
   return true;
}

bool ReadBoundCBuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, std::span<std::byte> destination)
{
   return D3D12::ReadBoundCBuffer(command_list, stage, slot, destination, false) == destination.size();
}

void TagResource(ID3D12GraphicsCommandList* command_list, uint64_t name_hash, ID3D12Resource* resource, D3D12_RESOURCE_STATES state, Tag tag)
{
   ComPtr<ID3D12Device> device;
   if (!command_list || !resource || FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return;
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device.Get());
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->runtime.size())
      return;
   const ComPtr<ID3D12Resource> active = ResolveActiveResource(resource);
   resource = active.Get();
   const Entry& entry = Get(*index);
   if (tag == Tag::Copy)
   {
      const bool copied = IsRead(entry) && CopyTag(command_list, device.Get(), *device_resources, entry, resource, state);
      std::scoped_lock lock(device_resources->mutex);
      if (device_resources->released)
         return;
      RuntimeSlot& slot = device_resources->runtime[*index];
      slot.tagged.Reset();
      slot.policy.OnCopy(copied);
      return;
   }
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return;
   RuntimeSlot& slot = device_resources->runtime[*index];
   slot.tagged = resource;
   slot.tagged_state = state;
   slot.policy.OnReference();
}

void TagResource(ID3D12GraphicsCommandList* command_list, uint64_t name_hash, Tag tag)
{
   ComPtr<ID3D12Device> device;
   if (!command_list || FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return;
   const auto texture = Allocator::D3D12::ReferenceWithState(command_list, device.Get(), name_hash);
   if (texture && texture->resource)
      TagResource(command_list, name_hash, texture->resource, texture->state, tag);
}

ID3D12Resource* TagBoundSRV(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, uint64_t name_hash, Tag tag, std::optional<D3D12_RESOURCE_STATES> state)
{
   const std::optional<D3D12::BoundSRV> bound = D3D12::FindBoundSRV(command_list, stage, slot);
   return TagFound(command_list, name_hash, bound ? bound->resource.Get() : nullptr, state.value_or(GetShaderReadState(stage)), tag);
}

ID3D12Resource* TagBoundRTV(ID3D12GraphicsCommandList* command_list, UINT slot, uint64_t name_hash, Tag tag, std::optional<D3D12_RESOURCE_STATES> state)
{
   const ComPtr<ID3D12Resource> resource = D3D12::FindBoundRTV(command_list, slot);
   return TagFound(command_list, name_hash, resource.Get(), state.value_or(D3D12_RESOURCE_STATE_RENDER_TARGET), tag);
}

ID3D12Resource* TagBoundDSV(ID3D12GraphicsCommandList* command_list, uint64_t name_hash, Tag tag, std::optional<D3D12_RESOURCE_STATES> state)
{
   const ComPtr<ID3D12Resource> resource = FindBoundDSV(command_list);
   return TagFound(command_list, name_hash, resource.Get(), state.value_or(D3D12_RESOURCE_STATE_DEPTH_WRITE), tag);
}

// ---- Managed textures and views ----

std::optional<D3D12::Texture> GetTexture(ID3D12Device* device, uint64_t name_hash, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
   D3D12_RESOURCE_STATES initial_state)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->runtime.size() || width == 0 || height == 0 || format == DXGI_FORMAT_UNKNOWN)
      return std::nullopt;
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return std::nullopt;
   Allocator::Usage usage = (flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ? Allocator::Usage::None : Allocator::Usage::ShaderRead;
   if (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
      usage = usage | Allocator::Usage::RenderTarget;
   if (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
      usage = usage | Allocator::Usage::UnorderedAccess;
   if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
      usage = usage | Allocator::Usage::DepthStencil;
   const Entry& entry = Get(*index);
   const std::optional<Allocator::D3D12::Texture> texture = Allocator::D3D12::Acquire(device, name_hash,
      {.name = entry.name, .width = width, .height = height, .format = format, .usage = usage, .invalidation = entry.invalidation}, initial_state);
   if (!texture)
      return std::nullopt;
   device_resources->runtime[*index].tagged.Reset();
   device_resources->runtime[*index].policy.OnManagedAcquired();
   return ToTexture(*texture);
}

std::optional<D3D12::Texture> FindTexture(ID3D12Device* device, uint64_t name_hash)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->runtime.size())
      return std::nullopt;
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return std::nullopt;
   // Loaded with the device, decayed to COMMON after its upload, and kept until the device is released
   if (Get(*index).kind == Kind::Texture)
   {
      ID3D12Resource* const resource = *index < device_resources->dds_textures.size() ? device_resources->dds_textures[*index].resource.Get() : nullptr;
      return resource ? std::optional(D3D12::Texture{.resource = resource}) : std::nullopt;
   }
   const std::optional<Allocator::D3D12::Texture> texture = Allocator::D3D12::Find(device, name_hash);
   return texture ? std::optional(ToTexture(*texture)) : std::nullopt;
}

D3D12::EntryResource FindResource(ID3D12Device* device, uint64_t name_hash)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->runtime.size())
      return {};
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return {};
   if (Get(*index).kind == Kind::Texture)
   {
      ID3D12Resource* const resource = *index < device_resources->dds_textures.size() ? device_resources->dds_textures[*index].resource.Get() : nullptr;
      return {.resource = resource};
   }
   const RuntimeSlot& slot = device_resources->runtime[*index];
   const auto key = slot.tagged ? std::optional(name_hash) : slot.GetOwnKey(name_hash);
   if (!key)
      return {};
   const auto own = Allocator::D3D12::Find(device, *key);
   if (slot.tagged && (!own || own->resource != slot.tagged.Get()))
      return {.resource = slot.tagged, .tagged = true, .reference = true, .state = slot.tagged_state};
   if (!own)
      return {};
   return {.resource = own->resource, .tagged = slot.tagged || slot.policy.IsCopySelected(), .state = own->state};
}

void SetState(ID3D12Device* device, uint64_t name_hash, D3D12_RESOURCE_STATES state)
{
   Allocator::D3D12::SetState(device, name_hash, state);
}

void D3D12::ReferenceResources(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, std::span<const uint64_t> names, std::span<EntryResource> resources)
{
   // Release any previous recording pins before taking the database lock.
   std::ranges::fill(resources, EntryResource{});
   DeviceResources* device_resources = command_list && device ? Hooks::Lifetime::GetState<DeviceResources>(device) : nullptr;
   if (!device_resources || names.size() != resources.size())
      return;
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return;
   for (size_t i = 0; i < names.size(); ++i)
   {
      const auto index = Find(names[i]);
      if (!index || *index >= device_resources->runtime.size())
         continue;
      const RuntimeSlot& slot = device_resources->runtime[*index];
      const auto key = slot.tagged ? std::optional(names[i]) : slot.GetOwnKey(names[i]);
      if (!key)
         continue;

      EntryResource& snapshot = resources[i];
      // A reference can name our own texture. Only use tracked state when the same allocation is retained.
      const auto own = Allocator::D3D12::ReferenceWithState(command_list, device, *key, slot.tagged.Get());
      if (own)
         snapshot = {.resource = own->resource, .tagged = slot.tagged || slot.policy.IsCopySelected(), .state = own->state};
      else if (slot.tagged)
         snapshot = {.resource = slot.tagged, .tagged = true, .reference = true, .state = slot.tagged_state};
   }
}

ID3D12Resource* D3D12::ReferenceTexture(ID3D12GraphicsCommandList* command_list, uint64_t name_hash)
{
   ComPtr<ID3D12Device> device;
   if (!command_list || FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return nullptr;
   return Allocator::D3D12::Reference(command_list, device.Get(), name_hash);
}

void ClearFrameTags(ID3D12Device* device)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   if (!device_resources)
      return;
   std::scoped_lock lock(device_resources->mutex);
   for (RuntimeSlot& slot : device_resources->runtime)
   {
      slot.tagged.Reset();
      slot.policy.ClearFrame();
   }
}

// ---- Luma bindings and table views ----

bool D3D12::BindRequested(ID3D12GraphicsCommandList* command_list, bool compute, std::span<const uint32_t> entries, const CustomData& custom, uint32_t table)
{
   if (entries.empty() || !Settings::IsEnabled())
      return true;
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings || !bindings->device_resources || bindings->bundle)
      return table == NO_TABLE;
   if (bindings->luma_parameter[compute] == UINT32_MAX)
   {
      ASSERT_ONCE_MSG(false, "A variant runs with a root signature Luma didn't extend");
      return false;
   }
   if (!BindTable(command_list, *bindings, compute, table))
      return false;
   for (const uint32_t entry_index : entries)
   {
      // Textures are in the table
      if (IsTexture(Get(entry_index).kind))
         continue;
      // Other kinds were reported when the variant was made
      const std::optional<uint32_t> index = LumaCBuffers::GetRootIndex(entry_index);
      if (!index)
         continue;
      UploadEntry(command_list, *bindings, *index, Get(entry_index), custom);
      Bind(command_list, *bindings, compute, *index);
   }
   return true;
}

#if DEVELOPMENT
std::span<const std::byte> D3D12::GetBoundCbuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, uint32_t entry)
{
   const CommandListBindingState* bindings = Hooks::Lifetime::GetState<CommandListBindingState>(command_list);
   const std::optional<uint32_t> index = LumaCBuffers::GetRootIndex(entry);
   if (!bindings || !index || !bindings->uploads[*index].done || !bindings->addresses[*index] ||
      bindings->set[stage == ShaderStage::Compute][*index] != bindings->addresses[*index])
      return {};
   return bindings->uploads[*index].bytes;
}
#endif

void D3D12::BindForBundle(ID3D12GraphicsCommandList* command_list)
{
   std::vector<uint32_t> entries;
   for (const Shaders::Request& request : LumaCBuffers::GetRequests())
      entries.push_back(request.entry);
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (bindings && bindings->luma_parameter[0] != UINT32_MAX)
      BindRequested(command_list, false, entries);
}

bool D3D12::BindCopySource(ID3D12GraphicsCommandList* command_list, ID3D12Resource* source, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc)
{
   if (!command_list || !source)
      return false;
   CommandListBindingState* bindings = GetCommandListBindings(command_list);
   if (!bindings || !bindings->device_resources || bindings->bundle || bindings->luma_parameter[0] == UINT32_MAX || !bindings->luma_table[0] || !bindings->heap)
      return false;
   const bool same_desc = desc ? bindings->copy_source_desc && std::memcmp(&*bindings->copy_source_desc, desc, sizeof(*desc)) == 0 : !bindings->copy_source_desc;
   if (bindings->copy_table_heap != bindings->heap || bindings->copy_source != source || !same_desc)
   {
      const std::optional<HeapTail::D3D12::RingRange> range = HeapTail::D3D12::AllocateRing(command_list, bindings->heap, Bindings::D3D12_TEXTURE_REGISTERS);
      if (!range)
         return false;
      WriteTable(std::get<ID3D12Device*>(bindings->target.device), *bindings->device_resources, nullptr, range->cpu, range->increment, source, desc);
      bindings->copy_source = source;
      bindings->copy_source_desc = desc ? std::optional(*desc) : std::nullopt;
      bindings->copy_table_heap = bindings->heap;
      bindings->copy_table = range->gpu;
      view_tables++;
   }
   SetTable(command_list, *bindings, false, bindings->copy_table);
   return true;
}

// ---- Stats ----

D3D12::Stats D3D12::GetStats()
{
   return {ring_bytes.load(), chunks.load(), texture_count.load(), table_count.load(), view_tables.load()};
}
} // namespace Database
} // namespace Resources
} // namespace Luma
