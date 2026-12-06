#include "Resources/D3D11/D3D11ResourcePool.hpp"

#include <Windows.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/ResourcePoolInternal.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Pool {
namespace {
constexpr uint64_t MIN_POOLED_BYTES = 4096ull;
constexpr uint64_t MIN_DEFERRED_RELEASE_BYTES = 64ull * 1024ull;
constexpr uint64_t MAX_POOLED_BYTES = 512ull * 1024ull * 1024ull;
constexpr uint64_t RETIRE_FRAMES = 3;
constexpr uint32_t PRESSURE_CHECK_INTERVAL_FRAMES = 30;
constexpr uint64_t MIN_AVAILABLE_SYSTEM_RAM_BYTES = 1536ull << 20;
constexpr uint64_t HARD_AVAILABLE_SYSTEM_RAM_BYTES = 1024ull << 20;
constexpr uint64_t PRESSURE_EVICT_IDLE_FRAMES = 180;
constexpr uint64_t PRESSURE_TEXTURE_EVICT_IDLE_FRAMES = 120;
constexpr size_t SHARD_COUNT = 16;

double QpcNowMs()
{
   static const double inv_freq_ms = []() {
      LARGE_INTEGER freq = {};
      QueryPerformanceFrequency(&freq);
      return freq.QuadPart > 0 ? 1000.0 / double(freq.QuadPart) : 0.0;
   }();
   LARGE_INTEGER now = {};
   QueryPerformanceCounter(&now);
   return double(now.QuadPart) * inv_freq_ms;
}

enum class ResourceCategory : uint8_t
{
   None,
   Upload,
   Readback,
   Default,
   Texture2D,
};

struct PoolKey
{
   ResourceCategory category = ResourceCategory::None;
   bool is_texture = false;
   uint32_t usage = 0;
   uint32_t bind_flags = 0;
   uint32_t cpu_access_flags = 0;
   uint32_t misc_flags = 0;
   uint32_t stride_or_array = 0;
   uint32_t width = 0;
   uint32_t height = 0;
   uint32_t mip_levels = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   uint32_t texture_layout = 0;

   bool operator==(const PoolKey&) const = default;
};

struct PoolKeyHash
{
   size_t operator()(const PoolKey& k) const noexcept
   {
      auto mix = [](size_t h, uint64_t v) { return h ^ (size_t(v) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2)); };
      size_t h = size_t(k.category) * 0x9E3779B97F4A7C15ull;
      h = mix(h, k.is_texture ? 1u : 0u);
      h = mix(h, k.usage);
      h = mix(h, k.bind_flags);
      h = mix(h, k.cpu_access_flags);
      h = mix(h, k.misc_flags);
      h = mix(h, k.stride_or_array);
      h = mix(h, k.width);
      h = mix(h, k.height);
      h = mix(h, k.mip_levels);
      h = mix(h, uint64_t(k.format));
      h = mix(h, k.texture_layout);
      return h;
   }
};

struct TrackedEntry
{
   IUnknown* resource = nullptr;
   const void* device_key = nullptr;
   ResourceCategory category = ResourceCategory::None;
   bool is_texture = false;
   bool poolable = false;
   uint64_t estimated_bytes = 0;
   PoolKey key;
   std::atomic<bool> checked_out{true};
   std::atomic<uint64_t> last_used_frame{0};
   uint64_t retire_frame = 0;
};

struct Shard
{
   std::shared_mutex mutex;
   std::unordered_map<IUnknown*, std::shared_ptr<TrackedEntry>> entries;
};

struct DevicePool
{
   const void* device_key = nullptr;
   ComPtr<IDXGIAdapter3> adapter;
   std::atomic<uint64_t> frame_index{0};
   uint64_t last_pressure_check_frame = 0;
   bool under_pressure = false;
   bool hard_pressure = false;

   std::mutex mutex;
   std::unordered_map<PoolKey, std::vector<std::shared_ptr<TrackedEntry>>, PoolKeyHash> free_lists;
   std::array<uint64_t, 5> pooled_bytes_by_cat = {};
   std::deque<std::shared_ptr<TrackedEntry>> retiring;
   std::deque<std::shared_ptr<TrackedEntry>> deferred_releases;

   std::atomic<uint64_t> upload_hits{0};
   std::atomic<uint64_t> upload_misses{0};
   std::atomic<uint64_t> readback_hits{0};
   std::atomic<uint64_t> readback_misses{0};
   std::atomic<uint64_t> default_hits{0};
   std::atomic<uint64_t> default_misses{0};
   std::atomic<uint64_t> texture_hits{0};
   std::atomic<uint64_t> texture_misses{0};
   std::atomic<uint32_t> pooled_buffers{0};
   std::atomic<uint64_t> pooled_bytes{0};
   std::atomic<uint32_t> retiring_buffers{0};
   std::atomic<uint32_t> deferred_queued{0};
   std::atomic<uint64_t> deferred_drained{0};
   std::atomic<float> worst_drain_ms{0.f};
};

struct GlobalState
{
   std::atomic<D3D11::ReleaseFn> orig_buffer_release{nullptr};
   std::atomic<D3D11::ReleaseFn> orig_texture2d_release{nullptr};
   std::array<Shard, SHARD_COUNT> shards;
   std::mutex registry_mutex;
   std::unordered_map<const void*, std::shared_ptr<DevicePool>> devices;
};

GlobalState& State()
{
   // Intentionally leaked: process-wide table queried on Release paths across late shutdown order.
   static GlobalState* state = new GlobalState();
   return *state;
}

Shard& GetShard(const IUnknown* resource)
{
   return State().shards[(reinterpret_cast<uintptr_t>(resource) >> 4) & (SHARD_COUNT - 1)];
}

std::shared_ptr<TrackedEntry> FindTracked(IUnknown* resource)
{
   if (!resource)
      return nullptr;
   Shard& shard = GetShard(resource);
   std::shared_lock lock(shard.mutex);
   const auto it = shard.entries.find(resource);
   return it != shard.entries.end() ? it->second : nullptr;
}

void EraseTracked(IUnknown* resource)
{
   if (!resource)
      return;
   Shard& shard = GetShard(resource);
   std::unique_lock lock(shard.mutex);
   shard.entries.erase(resource);
}

uint32_t BucketDynamicBufferBytes(uint32_t bytes)
{
   if (bytes <= MIN_POOLED_BYTES)
      return uint32_t(MIN_POOLED_BYTES);
   uint64_t pow2 = MIN_POOLED_BYTES;
   while (pow2 < bytes && pow2 < MAX_POOLED_BYTES)
      pow2 <<= 1;
   const uint64_t mid = (pow2 >> 1) + (pow2 >> 2);
   const uint64_t bucketed = (bytes <= mid && mid >= MIN_POOLED_BYTES) ? mid : pow2;
   return uint32_t(std::min<uint64_t>(bucketed, MAX_POOLED_BYTES));
}

bool CanBucketDynamicBuffer(const D3D11_BUFFER_DESC& desc)
{
   return desc.Usage == D3D11_USAGE_DYNAMIC && (desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) != 0 && desc.MiscFlags == 0 &&
          desc.StructureByteStride == 0 && (desc.BindFlags & ~(D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)) == 0 &&
          desc.ByteWidth >= MIN_POOLED_BYTES && desc.ByteWidth <= MAX_POOLED_BYTES;
}

ResourceCategory ClassifyBuffer(const D3D11_BUFFER_DESC& desc)
{
   const Options& opts = GetOptions();
   if (desc.ByteWidth < MIN_POOLED_BYTES || desc.ByteWidth > MAX_POOLED_BYTES)
      return ResourceCategory::None;
   if (desc.Usage == D3D11_USAGE_STAGING)
   {
      if ((desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) && opts.pool_upload_buffers)
         return ResourceCategory::Upload;
      if ((desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ) && opts.pool_readback_buffers)
         return ResourceCategory::Readback;
   }
   else if (desc.Usage == D3D11_USAGE_DYNAMIC && opts.pool_upload_buffers)
   {
      if ((desc.CPUAccessFlags & D3D11_CPU_ACCESS_WRITE) && desc.MiscFlags == 0)
         return ResourceCategory::Upload;
   }
   else if (desc.Usage == D3D11_USAGE_DEFAULT && opts.pool_default_buffers)
   {
      if (desc.CPUAccessFlags == 0 && (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) == 0 &&
          (desc.MiscFlags == 0 || desc.MiscFlags == D3D11_RESOURCE_MISC_BUFFER_STRUCTURED))
         return ResourceCategory::Default;
   }
   return ResourceCategory::None;
}

ResourceCategory ClassifyTexture2D(const D3D11_TEXTURE2D_DESC1& desc)
{
   const Options& opts = GetOptions();
   if (!opts.pool_streaming_textures)
      return ResourceCategory::None;
   if (desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality != 0 || desc.Width < 16 || desc.Height < 16 || desc.MiscFlags != 0 ||
       desc.TextureLayout != D3D11_TEXTURE_LAYOUT_UNDEFINED)
      return ResourceCategory::None;
   if ((desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) != 0)
      return ResourceCategory::None;
   if (desc.Usage == D3D11_USAGE_DEFAULT || desc.Usage == D3D11_USAGE_STAGING)
      return ResourceCategory::Texture2D;
   return ResourceCategory::None;
}

uint32_t EstimateBitsPerPixel(DXGI_FORMAT format)
{
   switch (format)
   {
   case DXGI_FORMAT_BC1_TYPELESS:
   case DXGI_FORMAT_BC1_UNORM:
   case DXGI_FORMAT_BC1_UNORM_SRGB:
   case DXGI_FORMAT_BC4_TYPELESS:
   case DXGI_FORMAT_BC4_UNORM:
   case DXGI_FORMAT_BC4_SNORM:
      return 4;
   case DXGI_FORMAT_BC2_TYPELESS:
   case DXGI_FORMAT_BC2_UNORM:
   case DXGI_FORMAT_BC2_UNORM_SRGB:
   case DXGI_FORMAT_BC3_TYPELESS:
   case DXGI_FORMAT_BC3_UNORM:
   case DXGI_FORMAT_BC3_UNORM_SRGB:
   case DXGI_FORMAT_BC5_TYPELESS:
   case DXGI_FORMAT_BC5_UNORM:
   case DXGI_FORMAT_BC5_SNORM:
   case DXGI_FORMAT_BC6H_TYPELESS:
   case DXGI_FORMAT_BC6H_UF16:
   case DXGI_FORMAT_BC6H_SF16:
   case DXGI_FORMAT_BC7_TYPELESS:
   case DXGI_FORMAT_BC7_UNORM:
   case DXGI_FORMAT_BC7_UNORM_SRGB:
   case DXGI_FORMAT_R8_TYPELESS:
   case DXGI_FORMAT_R8_UNORM:
   case DXGI_FORMAT_R8_UINT:
   case DXGI_FORMAT_R8_SNORM:
   case DXGI_FORMAT_R8_SINT:
   case DXGI_FORMAT_A8_UNORM:
      return 8;
   case DXGI_FORMAT_R16_TYPELESS:
   case DXGI_FORMAT_R16_FLOAT:
   case DXGI_FORMAT_R16_UNORM:
   case DXGI_FORMAT_R16_UINT:
   case DXGI_FORMAT_R16_SNORM:
   case DXGI_FORMAT_R16_SINT:
   case DXGI_FORMAT_D16_UNORM:
   case DXGI_FORMAT_R8G8_TYPELESS:
   case DXGI_FORMAT_R8G8_UNORM:
   case DXGI_FORMAT_R8G8_UINT:
   case DXGI_FORMAT_R8G8_SNORM:
   case DXGI_FORMAT_R8G8_SINT:
   case DXGI_FORMAT_B5G6R5_UNORM:
   case DXGI_FORMAT_B5G5R5A1_UNORM:
      return 16;
   case DXGI_FORMAT_R16G16B16A16_TYPELESS:
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R16G16B16A16_UNORM:
   case DXGI_FORMAT_R16G16B16A16_UINT:
   case DXGI_FORMAT_R16G16B16A16_SNORM:
   case DXGI_FORMAT_R16G16B16A16_SINT:
   case DXGI_FORMAT_R32G32_TYPELESS:
   case DXGI_FORMAT_R32G32_FLOAT:
   case DXGI_FORMAT_R32G32_UINT:
   case DXGI_FORMAT_R32G32_SINT:
      return 64;
   case DXGI_FORMAT_R32G32B32A32_TYPELESS:
   case DXGI_FORMAT_R32G32B32A32_FLOAT:
   case DXGI_FORMAT_R32G32B32A32_UINT:
   case DXGI_FORMAT_R32G32B32A32_SINT:
      return 128;
   default:
      return 32;
   }
}

uint64_t EstimateTexture2DBytes(const D3D11_TEXTURE2D_DESC1& desc)
{
   const uint32_t bpp = EstimateBitsPerPixel(desc.Format);
   const uint32_t mips = desc.MipLevels == 0 ? 8u : desc.MipLevels;
   const uint64_t base = (uint64_t(desc.Width) * uint64_t(desc.Height) * std::max<uint32_t>(bpp, 8u)) / 8ull;
   const uint64_t with_mips = mips > 1 ? (base * 4ull) / 3ull : base;
   return with_mips * std::max<uint32_t>(1u, desc.ArraySize);
}

PoolKey MakeBufferKey(ResourceCategory cat, const D3D11_BUFFER_DESC& desc)
{
   return {
      .category = cat,
      .is_texture = false,
      .usage = uint32_t(desc.Usage),
      .bind_flags = desc.BindFlags,
      .cpu_access_flags = desc.CPUAccessFlags,
      .misc_flags = desc.MiscFlags,
      .stride_or_array = desc.StructureByteStride,
      .width = desc.ByteWidth,
   };
}

PoolKey MakeTexture2DKey(const D3D11_TEXTURE2D_DESC1& desc)
{
   return {
      .category = ResourceCategory::Texture2D,
      .is_texture = true,
      .usage = uint32_t(desc.Usage),
      .bind_flags = desc.BindFlags,
      .cpu_access_flags = desc.CPUAccessFlags,
      .misc_flags = desc.MiscFlags,
      .stride_or_array = desc.ArraySize,
      .width = desc.Width,
      .height = desc.Height,
      .mip_levels = desc.MipLevels,
      .format = desc.Format,
      .texture_layout = uint32_t(desc.TextureLayout),
   };
}

uint64_t CategoryCapBytes(ResourceCategory cat)
{
   const Options& opts = GetOptions();
   switch (cat)
   {
   case ResourceCategory::Upload: return uint64_t(opts.max_upload_pool_mb) << 20;
   case ResourceCategory::Readback: return uint64_t(opts.max_readback_pool_mb) << 20;
   case ResourceCategory::Default: return uint64_t(opts.max_default_pool_mb) << 20;
   case ResourceCategory::Texture2D: return uint64_t(opts.max_texture_pool_mb) << 20;
   default: return 0;
   }
}

void RecordHit(DevicePool& pool, ResourceCategory cat)
{
   switch (cat)
   {
   case ResourceCategory::Upload: pool.upload_hits.fetch_add(1, std::memory_order_relaxed); break;
   case ResourceCategory::Readback: pool.readback_hits.fetch_add(1, std::memory_order_relaxed); break;
   case ResourceCategory::Default: pool.default_hits.fetch_add(1, std::memory_order_relaxed); break;
   case ResourceCategory::Texture2D: pool.texture_hits.fetch_add(1, std::memory_order_relaxed); break;
   default: break;
   }
}

void RecordMiss(DevicePool& pool, ResourceCategory cat)
{
   switch (cat)
   {
   case ResourceCategory::Upload: pool.upload_misses.fetch_add(1, std::memory_order_relaxed); break;
   case ResourceCategory::Readback: pool.readback_misses.fetch_add(1, std::memory_order_relaxed); break;
   case ResourceCategory::Default: pool.default_misses.fetch_add(1, std::memory_order_relaxed); break;
   case ResourceCategory::Texture2D: pool.texture_misses.fetch_add(1, std::memory_order_relaxed); break;
   default: break;
   }
}

std::shared_ptr<DevicePool> FindDevicePool(ID3D11Device* device)
{
   const void* key = Hooks::DeviceProxy::GetDeviceKey(device);
   if (!key)
      return nullptr;
   GlobalState& gs = State();
   std::scoped_lock lock(gs.registry_mutex);
   const auto it = gs.devices.find(key);
   return it != gs.devices.end() ? it->second : nullptr;
}

std::shared_ptr<DevicePool> FindDevicePoolByKey(const void* key)
{
   if (!key)
      return nullptr;
   GlobalState& gs = State();
   std::scoped_lock lock(gs.registry_mutex);
   const auto it = gs.devices.find(key);
   return it != gs.devices.end() ? it->second : nullptr;
}

std::shared_ptr<DevicePool> GetOrCreateDevicePool(ID3D11Device* device)
{
   const void* key = Hooks::DeviceProxy::GetDeviceKey(device);
   if (!key)
      return nullptr;
   GlobalState& gs = State();
   std::scoped_lock lock(gs.registry_mutex);
   auto& slot = gs.devices[key];
   if (!slot)
   {
      slot = std::make_shared<DevicePool>();
      slot->device_key = key;
      Hooks::Scope::Guard scope;
      ComPtr<IDXGIDevice> dxgi_device;
      if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))))
      {
         ComPtr<IDXGIAdapter> adapter;
         if (SUCCEEDED(dxgi_device->GetAdapter(&adapter)))
            adapter.As(&slot->adapter);
      }
   }
   return slot;
}

struct MemoryPressure
{
   bool soft = false;
   bool hard = false;
};

MemoryPressure QueryMemoryPressure(const DevicePool& pool)
{
   MemoryPressure result;
   MEMORYSTATUSEX mem = {sizeof(MEMORYSTATUSEX)};
   if (GlobalMemoryStatusEx(&mem))
   {
      if (mem.ullAvailPhys < MIN_AVAILABLE_SYSTEM_RAM_BYTES || mem.ullAvailPageFile < MIN_AVAILABLE_SYSTEM_RAM_BYTES)
         result.soft = true;
      if (mem.ullAvailPhys < HARD_AVAILABLE_SYSTEM_RAM_BYTES || mem.ullAvailPageFile < HARD_AVAILABLE_SYSTEM_RAM_BYTES)
         result.hard = true;
   }
   if (pool.adapter)
   {
      DXGI_QUERY_VIDEO_MEMORY_INFO vmi = {};
      if (SUCCEEDED(pool.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vmi)) && vmi.Budget > 0)
      {
         if (vmi.CurrentUsage > (vmi.Budget * 88ull) / 100ull)
            result.soft = true;
         if (vmi.CurrentUsage >= (vmi.Budget * 96ull) / 100ull)
            result.hard = true;
      }
   }
   return result;
}

void DestroyPooledResource(const std::shared_ptr<TrackedEntry>& entry)
{
   if (!entry || !entry->resource)
      return;
   EraseTracked(entry->resource);
   Hooks::Scope::Guard scope;
   const D3D11::ReleaseFn release_fn = entry->is_texture
      ? State().orig_texture2d_release.load(std::memory_order_acquire)
      : State().orig_buffer_release.load(std::memory_order_acquire);
   if (release_fn)
      release_fn(entry->resource);
   else
      entry->resource->Release();
   entry->resource = nullptr;
}

void AddToFreeListLocked(DevicePool& pool, const std::shared_ptr<TrackedEntry>& entry)
{
   const uint64_t cap = CategoryCapBytes(entry->category);
   if (pool.hard_pressure || (cap > 0 && pool.pooled_bytes_by_cat[size_t(entry->category)] + entry->estimated_bytes > cap))
   {
      pool.deferred_releases.push_back(entry);
      pool.deferred_queued.fetch_add(1, std::memory_order_relaxed);
      return;
   }
   pool.free_lists[entry->key].push_back(entry);
   pool.pooled_bytes_by_cat[size_t(entry->category)] += entry->estimated_bytes;
   pool.pooled_bytes.fetch_add(entry->estimated_bytes, std::memory_order_relaxed);
   pool.pooled_buffers.fetch_add(1, std::memory_order_relaxed);
}

void RetireReadyLocked(DevicePool& pool, uint64_t frame)
{
   while (!pool.retiring.empty())
   {
      const std::shared_ptr<TrackedEntry>& front = pool.retiring.front();
      if (frame < front->retire_frame)
         break;
      std::shared_ptr<TrackedEntry> entry = std::move(pool.retiring.front());
      pool.retiring.pop_front();
      AddToFreeListLocked(pool, entry);
   }
   pool.retiring_buffers.store(uint32_t(pool.retiring.size()), std::memory_order_relaxed);
}

bool TryAcquireByKey(ID3D11Device* device, const PoolKey& key, IUnknown** out_resource)
{
   const std::shared_ptr<DevicePool> pool = FindDevicePool(device);
   if (!pool)
      return false;

   const uint64_t frame = pool->frame_index.load(std::memory_order_relaxed);
   std::shared_ptr<TrackedEntry> reused;
   {
      std::scoped_lock lock(pool->mutex);
      RetireReadyLocked(*pool, frame);
      const auto it = pool->free_lists.find(key);
      if (it == pool->free_lists.end() || it->second.empty())
         return false;
      reused = std::move(it->second.back());
      it->second.pop_back();
      pool->pooled_bytes_by_cat[size_t(key.category)] -= reused->estimated_bytes;
      pool->pooled_bytes.fetch_sub(reused->estimated_bytes, std::memory_order_relaxed);
      pool->pooled_buffers.fetch_sub(1, std::memory_order_relaxed);
   }

   reused->checked_out.store(true, std::memory_order_release);
   reused->last_used_frame.store(frame, std::memory_order_relaxed);
   {
      Hooks::Scope::Guard scope;
      reused->resource->AddRef();
   }
   *out_resource = reused->resource;
   RecordHit(*pool, key.category);
   return true;
}

void TrackCreatedResource(ID3D11Device* device, IUnknown* resource, ResourceCategory cat, bool is_texture, const PoolKey& key,
   uint64_t estimated_bytes)
{
   const Options& opts = GetOptions();
   const bool poolable = cat != ResourceCategory::None;
   if (!poolable && (!opts.throttle_releases || estimated_bytes < MIN_DEFERRED_RELEASE_BYTES))
      return;
   const std::shared_ptr<DevicePool> pool = GetOrCreateDevicePool(device);
   if (!pool)
      return;

   auto entry = std::make_shared<TrackedEntry>();
   entry->resource = resource;
   entry->device_key = pool->device_key;
   entry->category = cat;
   entry->is_texture = is_texture;
   entry->poolable = poolable;
   entry->estimated_bytes = estimated_bytes;
   entry->key = key;
   entry->last_used_frame.store(pool->frame_index.load(std::memory_order_relaxed), std::memory_order_relaxed);
   if (poolable)
      RecordMiss(*pool, cat);

   {
      Hooks::Scope::Guard scope;
      resource->AddRef();
   }

   Shard& shard = GetShard(resource);
   std::unique_lock lock(shard.mutex);
   shard.entries.emplace(resource, std::move(entry));
}
} // namespace

namespace D3D11 {
Stats GetBackendStats()
{
   Stats stats;
   if (!IsNeeded())
      return stats;
   GlobalState& gs = State();
   std::scoped_lock lock(gs.registry_mutex);
   for (const auto& [key, pool] : gs.devices)
   {
      stats.upload_hits += pool->upload_hits.load(std::memory_order_relaxed);
      stats.upload_misses += pool->upload_misses.load(std::memory_order_relaxed);
      stats.readback_hits += pool->readback_hits.load(std::memory_order_relaxed);
      stats.readback_misses += pool->readback_misses.load(std::memory_order_relaxed);
      stats.default_hits += pool->default_hits.load(std::memory_order_relaxed);
      stats.default_misses += pool->default_misses.load(std::memory_order_relaxed);
      stats.texture_hits += pool->texture_hits.load(std::memory_order_relaxed);
      stats.texture_misses += pool->texture_misses.load(std::memory_order_relaxed);
      stats.pooled_buffers += pool->pooled_buffers.load(std::memory_order_relaxed);
      stats.pooled_bytes += pool->pooled_bytes.load(std::memory_order_relaxed);
      stats.retiring_buffers += pool->retiring_buffers.load(std::memory_order_relaxed);
      stats.deferred_queued += pool->deferred_queued.load(std::memory_order_relaxed);
      stats.deferred_drained += pool->deferred_drained.load(std::memory_order_relaxed);
      stats.worst_drain_ms = std::max(stats.worst_drain_ms, pool->worst_drain_ms.load(std::memory_order_relaxed));
   }
   return stats;
}

void SetOriginalFunctions(ReleaseFn buffer_release, ReleaseFn texture2d_release)
{
   GlobalState& gs = State();
   if (buffer_release)
      gs.orig_buffer_release.store(buffer_release, std::memory_order_release);
   if (texture2d_release)
      gs.orig_texture2d_release.store(texture2d_release, std::memory_order_release);
}

bool TryAcquireBuffer(ID3D11Device* device, D3D11_BUFFER_DESC& desc, ID3D11Buffer** out_buffer)
{
   if (!IsActive() || !device || !out_buffer)
      return false;
   if (CanBucketDynamicBuffer(desc))
      desc.ByteWidth = BucketDynamicBufferBytes(desc.ByteWidth);
   const ResourceCategory cat = ClassifyBuffer(desc);
   if (cat == ResourceCategory::None)
      return false;
   IUnknown* resource = nullptr;
   if (!TryAcquireByKey(device, MakeBufferKey(cat, desc), &resource))
      return false;
   *out_buffer = static_cast<ID3D11Buffer*>(resource);
   return true;
}

void RegisterBuffer(ID3D11Device* device, ID3D11Buffer* buffer, const D3D11_BUFFER_DESC& desc)
{
   if (!IsActive() || !device || !buffer)
      return;
   const ResourceCategory cat = ClassifyBuffer(desc);
   TrackCreatedResource(device, buffer, cat, false, cat != ResourceCategory::None ? MakeBufferKey(cat, desc) : PoolKey{}, desc.ByteWidth);
}

bool TryAcquireTexture2D(ID3D11Device* device, const D3D11_TEXTURE2D_DESC1& desc, ID3D11Texture2D** out_texture)
{
   if (!IsActive() || !device || !out_texture)
      return false;
   const ResourceCategory cat = ClassifyTexture2D(desc);
   if (cat == ResourceCategory::None)
      return false;
   IUnknown* resource = nullptr;
   if (!TryAcquireByKey(device, MakeTexture2DKey(desc), &resource))
      return false;
   *out_texture = static_cast<ID3D11Texture2D*>(resource);
   return true;
}

void RegisterTexture2D(ID3D11Device* device, ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC1& desc)
{
   if (!IsActive() || !device || !texture)
      return;
   const ResourceCategory cat = ClassifyTexture2D(desc);
   TrackCreatedResource(device, texture, cat, true, cat != ResourceCategory::None ? MakeTexture2DKey(desc) : PoolKey{},
      EstimateTexture2DBytes(desc));
}

ULONG OnRelease(IUnknown* resource, ReleaseFn orig_release)
{
   if (!resource || !orig_release)
      return 0;

   const ULONG remaining = orig_release(resource);
   if (remaining != 1)
      return remaining;

   const std::shared_ptr<TrackedEntry> entry = FindTracked(resource);
   if (!entry || !entry->checked_out.load(std::memory_order_acquire))
      return 1;

   bool expected = true;
   if (!entry->checked_out.compare_exchange_strong(expected, false, std::memory_order_acq_rel))
      return 1;

   const std::shared_ptr<DevicePool> pool = FindDevicePoolByKey(entry->device_key);
   const bool active = IsActive();
   if (pool && entry->poolable && active)
   {
      const uint64_t frame = pool->frame_index.load(std::memory_order_relaxed);
      entry->last_used_frame.store(frame, std::memory_order_relaxed);
      entry->retire_frame = frame + RETIRE_FRAMES;
      std::scoped_lock lock(pool->mutex);
      pool->retiring.push_back(entry);
      pool->retiring_buffers.store(uint32_t(pool->retiring.size()), std::memory_order_relaxed);
      return 0;
   }
   if (pool && GetOptions().throttle_releases && !pool->hard_pressure && active)
   {
      std::scoped_lock lock(pool->mutex);
      pool->deferred_releases.push_back(entry);
      pool->deferred_queued.fetch_add(1, std::memory_order_relaxed);
      return 0;
   }
   DestroyPooledResource(entry);
   return 0;
}

void OnPresent(ID3D11Device* device)
{
   const std::shared_ptr<DevicePool> pool = FindDevicePool(device);
   if (!pool)
      return;

   const uint64_t frame = pool->frame_index.fetch_add(1, std::memory_order_relaxed) + 1;
   const bool active = IsActive();
   const Options& opts = GetOptions();
   if (frame - pool->last_pressure_check_frame >= PRESSURE_CHECK_INTERVAL_FRAMES || pool->last_pressure_check_frame == 0)
   {
      pool->last_pressure_check_frame = frame;
      const MemoryPressure p = QueryMemoryPressure(*pool);
      pool->under_pressure = p.soft;
      pool->hard_pressure = p.hard;
   }
   const bool flush_all = !active || pool->hard_pressure || !opts.throttle_releases;

   std::vector<std::shared_ptr<TrackedEntry>> to_release;
   {
      std::scoped_lock lock(pool->mutex);
      RetireReadyLocked(*pool, frame);
      if (!active)
      {
         for (auto& [key, vec] : pool->free_lists)
         {
            for (std::shared_ptr<TrackedEntry>& e : vec)
            {
               pool->deferred_releases.push_back(std::move(e));
               pool->deferred_queued.fetch_add(1, std::memory_order_relaxed);
            }
         }
         pool->free_lists.clear();
         pool->pooled_bytes_by_cat.fill(0);
         pool->pooled_bytes.store(0, std::memory_order_relaxed);
         pool->pooled_buffers.store(0, std::memory_order_relaxed);
      }
      else
      {
         const uint64_t idle_threshold = pool->under_pressure ? PRESSURE_EVICT_IDLE_FRAMES : uint64_t(opts.idle_evict_frames);
         if (idle_threshold > 0)
         {
            for (auto& [key, vec] : pool->free_lists)
            {
               const uint64_t cat_idle = (pool->under_pressure && key.category == ResourceCategory::Texture2D)
                  ? PRESSURE_TEXTURE_EVICT_IDLE_FRAMES
                  : idle_threshold;
               for (auto it = vec.begin(); it != vec.end();)
               {
                  if (frame - (*it)->last_used_frame.load(std::memory_order_relaxed) >= cat_idle)
                  {
                     std::shared_ptr<TrackedEntry> evicted = std::move(*it);
                     *it = std::move(vec.back());
                     vec.pop_back();
                     pool->pooled_bytes_by_cat[size_t(key.category)] -= evicted->estimated_bytes;
                     pool->pooled_bytes.fetch_sub(evicted->estimated_bytes, std::memory_order_relaxed);
                     pool->pooled_buffers.fetch_sub(1, std::memory_order_relaxed);
                     pool->deferred_releases.push_back(std::move(evicted));
                     pool->deferred_queued.fetch_add(1, std::memory_order_relaxed);
                     if (!pool->under_pressure)
                        break;
                  }
                  else
                  {
                     ++it;
                  }
               }
               if (!pool->under_pressure && !pool->deferred_releases.empty())
                  break;
            }
         }
      }

      if (flush_all && !pool->deferred_releases.empty())
      {
         while (!pool->deferred_releases.empty())
         {
            to_release.push_back(std::move(pool->deferred_releases.front()));
            pool->deferred_releases.pop_front();
         }
      }
   }

   const double start_ms = QpcNowMs();
   bool any_drained = false;
   if (!to_release.empty())
   {
      any_drained = true;
      for (const std::shared_ptr<TrackedEntry>& e : to_release)
      {
         DestroyPooledResource(e);
         pool->deferred_drained.fetch_add(1, std::memory_order_relaxed);
         pool->deferred_queued.fetch_sub(1, std::memory_order_relaxed);
      }
   }
   else if (!flush_all)
   {
      const double budget_ms = double(std::max(0.25f, opts.release_budget_ms));
      for (;;)
      {
         std::shared_ptr<TrackedEntry> e;
         {
            std::scoped_lock lock(pool->mutex);
            if (pool->deferred_releases.empty())
               break;
            e = std::move(pool->deferred_releases.front());
            pool->deferred_releases.pop_front();
         }
         any_drained = true;
         DestroyPooledResource(e);
         pool->deferred_drained.fetch_add(1, std::memory_order_relaxed);
         pool->deferred_queued.fetch_sub(1, std::memory_order_relaxed);
         if (QpcNowMs() - start_ms >= budget_ms)
            break;
      }
   }

   if (!any_drained)
      return;
   const float elapsed_ms = float(QpcNowMs() - start_ms);
   float prev_worst = pool->worst_drain_ms.load(std::memory_order_relaxed);
   while (elapsed_ms > prev_worst && !pool->worst_drain_ms.compare_exchange_weak(prev_worst, elapsed_ms, std::memory_order_relaxed))
   {}
}

void FlushDevice(ID3D11Device* device)
{
   const std::shared_ptr<DevicePool> pool = FindDevicePool(device);
   if (!pool)
      return;
   std::vector<std::shared_ptr<TrackedEntry>> to_release;
   {
      std::scoped_lock lock(pool->mutex);
      while (!pool->retiring.empty())
      {
         to_release.push_back(std::move(pool->retiring.front()));
         pool->retiring.pop_front();
      }
      pool->retiring_buffers.store(0, std::memory_order_relaxed);
      while (!pool->deferred_releases.empty())
      {
         to_release.push_back(std::move(pool->deferred_releases.front()));
         pool->deferred_releases.pop_front();
      }
      for (auto& [k, vec] : pool->free_lists)
      {
         for (std::shared_ptr<TrackedEntry>& e : vec)
            to_release.push_back(std::move(e));
      }
      pool->free_lists.clear();
      pool->pooled_bytes_by_cat.fill(0);
      pool->pooled_bytes.store(0, std::memory_order_relaxed);
      pool->pooled_buffers.store(0, std::memory_order_relaxed);
      pool->deferred_queued.store(0, std::memory_order_relaxed);
   }
   for (const std::shared_ptr<TrackedEntry>& e : to_release)
   {
      DestroyPooledResource(e);
      pool->deferred_drained.fetch_add(1, std::memory_order_relaxed);
   }
}

void ReleaseDeviceObjects(ID3D11Device* device)
{
   const void* key = Hooks::DeviceProxy::GetDeviceKey(device);
   if (!key)
      return;
   std::shared_ptr<DevicePool> pool;
   {
      GlobalState& gs = State();
      std::scoped_lock lock(gs.registry_mutex);
      const auto it = gs.devices.find(key);
      if (it == gs.devices.end())
         return;
      pool = std::move(it->second);
      gs.devices.erase(it);
   }

   std::vector<std::shared_ptr<TrackedEntry>> to_release;
   {
      std::scoped_lock lock(pool->mutex);
      while (!pool->deferred_releases.empty())
      {
         to_release.push_back(std::move(pool->deferred_releases.front()));
         pool->deferred_releases.pop_front();
      }
      while (!pool->retiring.empty())
      {
         to_release.push_back(std::move(pool->retiring.front()));
         pool->retiring.pop_front();
      }
      for (auto& [k, vec] : pool->free_lists)
      {
         for (std::shared_ptr<TrackedEntry>& e : vec)
            to_release.push_back(std::move(e));
      }
      pool->free_lists.clear();
      pool->pooled_bytes_by_cat.fill(0);
      pool->pooled_bytes.store(0, std::memory_order_relaxed);
      pool->pooled_buffers.store(0, std::memory_order_relaxed);
      pool->retiring_buffers.store(0, std::memory_order_relaxed);
      pool->deferred_queued.store(0, std::memory_order_relaxed);
   }

   std::vector<std::shared_ptr<TrackedEntry>> checked_out;
   for (Shard& shard : State().shards)
   {
      std::unique_lock lock(shard.mutex);
      for (auto it = shard.entries.begin(); it != shard.entries.end();)
      {
         if (it->second && it->second->device_key == key)
         {
            checked_out.push_back(it->second);
            it = shard.entries.erase(it);
         }
         else
         {
            ++it;
         }
      }
   }

   for (const std::shared_ptr<TrackedEntry>& e : to_release)
      DestroyPooledResource(e);
   for (const std::shared_ptr<TrackedEntry>& e : checked_out)
   {
      if (e->checked_out.load(std::memory_order_acquire))
         DestroyPooledResource(e);
   }
}
} // namespace D3D11
} // namespace Pool
} // namespace Resources
} // namespace Luma
