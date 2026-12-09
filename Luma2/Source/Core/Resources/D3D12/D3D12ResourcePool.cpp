#include "Resources/D3D12/D3D12ResourcePool.hpp"

#include <Windows.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourcePoolInternal.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Pool {
namespace {
constexpr uint64_t MIN_POOLED_BYTES = 64ull * 1024ull;
constexpr uint64_t MAX_POOLED_BYTES = 1024ull * 1024ull * 1024ull;
constexpr uint32_t PRESSURE_CHECK_INTERVAL_FRAMES = 30;
constexpr uint64_t MIN_AVAILABLE_SYSTEM_RAM_BYTES = 1536ull << 20;
constexpr uint64_t HARD_AVAILABLE_SYSTEM_RAM_BYTES = 1024ull << 20;
constexpr uint64_t PRESSURE_EVICT_IDLE_FRAMES = 180;
constexpr uint64_t PRESSURE_TEXTURE_EVICT_IDLE_FRAMES = 120;
constexpr uint64_t TEXTURE_HEAP_BYTES = 32ull << 20;
constexpr uint64_t MAX_PLACED_TEXTURE_BYTES = 32ull << 20;
constexpr uint64_t PREWARM_FREE_THRESHOLD_BYTES = 32ull << 20;
constexpr size_t SHARD_COUNT = 16;

uint64_t NextPow2(uint64_t v)
{
   if (v <= 1)
      return 1;
   --v;
   v |= v >> 1;
   v |= v >> 2;
   v |= v >> 4;
   v |= v >> 8;
   v |= v >> 16;
   v |= v >> 32;
   return v + 1;
}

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

enum class BufferCategory : uint8_t
{
   None,
   Upload,
   Readback,
   Default,
   Texture2D,
};

struct PoolKey
{
   BufferCategory category = BufferCategory::None;
   D3D12_HEAP_FLAGS heap_flags = D3D12_HEAP_FLAG_NONE;
   D3D12_RESOURCE_FLAGS resource_flags = D3D12_RESOURCE_FLAG_NONE;
   D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON;
   uint64_t allocated_width = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   uint32_t height = 0;
   uint16_t depth_or_array = 0;
   uint16_t mip_levels = 0;

   bool operator==(const PoolKey&) const = default;
};

struct PoolKeyHash
{
   size_t operator()(const PoolKey& k) const noexcept
   {
      size_t h = size_t(k.category) * 0x9E3779B97F4A7C15ull;
      h ^= size_t(k.heap_flags) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
      h ^= size_t(k.resource_flags) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
      h ^= size_t(k.initial_state) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
      h ^= size_t(k.allocated_width) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
      h ^= size_t(k.format) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
      h ^= (size_t(k.height) << 32) ^ (size_t(k.depth_or_array) << 16) ^ size_t(k.mip_levels);
      return h;
   }
};

struct QueueFence
{
   std::mutex mutex;
   ComPtr<ID3D12Fence> fence;
   uint64_t fence_value = 0;
   std::atomic<bool> alive{true};
};

struct FenceMark
{
   std::shared_ptr<QueueFence> queue;
   uint64_t value = 0;
};

struct HeapRange
{
   uint64_t offset = 0;
   uint64_t size = 0;
};

struct TextureHeap
{
   ComPtr<ID3D12Heap> heap;
   uint64_t total_bytes = 0;
   uint64_t used_bytes = 0;
   uint32_t creation_node_mask = 1;
   uint32_t visible_node_mask = 1;
   uint64_t last_used_frame = 0;
   std::vector<HeapRange> free_ranges;
};

bool AllocFromHeap(TextureHeap& h, uint64_t size, uint64_t align, uint64_t& out_offset)
{
   size_t best_index = SIZE_MAX;
   uint64_t best_size = UINT64_MAX;
   uint64_t best_aligned = 0;
   for (size_t i = 0; i < h.free_ranges.size(); ++i)
   {
      const HeapRange r = h.free_ranges[i];
      const uint64_t aligned = (r.offset + align - 1) & ~(align - 1);
      if (aligned < r.offset || aligned + size > r.offset + r.size)
         continue;
      if (r.size < best_size)
      {
         best_size = r.size;
         best_index = i;
         best_aligned = aligned;
         if (r.size == size)
            break;
      }
   }
   if (best_index == SIZE_MAX)
      return false;

   const HeapRange r = h.free_ranges[best_index];
   const uint64_t lead = best_aligned - r.offset;
   const uint64_t tail_start = best_aligned + size;
   const uint64_t tail = (r.offset + r.size) - tail_start;
   if (lead > 0 && tail > 0)
   {
      h.free_ranges[best_index] = {r.offset, lead};
      h.free_ranges.insert(h.free_ranges.begin() + ptrdiff_t(best_index + 1), HeapRange{tail_start, tail});
   }
   else if (lead > 0)
   {
      h.free_ranges[best_index] = {r.offset, lead};
   }
   else if (tail > 0)
   {
      h.free_ranges[best_index] = {tail_start, tail};
   }
   else
   {
      h.free_ranges.erase(h.free_ranges.begin() + ptrdiff_t(best_index));
   }
   h.used_bytes += size;
   out_offset = best_aligned;
   return true;
}

void FreeToHeap(TextureHeap& h, uint64_t offset, uint64_t size)
{
   if (size == 0)
      return;
   h.used_bytes = h.used_bytes >= size ? (h.used_bytes - size) : 0;
   auto it = std::lower_bound(h.free_ranges.begin(), h.free_ranges.end(), offset,
      [](const HeapRange& r, uint64_t off) { return r.offset < off; });
   it = h.free_ranges.insert(it, HeapRange{offset, size});
   if (it != h.free_ranges.begin())
   {
      auto prev = std::prev(it);
      if (prev->offset + prev->size == it->offset)
      {
         prev->size += it->size;
         h.free_ranges.erase(it);
         it = prev;
      }
   }
   auto next = std::next(it);
   if (next != h.free_ranges.end() && it->offset + it->size == next->offset)
   {
      it->size += next->size;
      h.free_ranges.erase(next);
   }
}

struct TrackedEntry
{
   ID3D12Resource* resource = nullptr;
   const void* device_key = nullptr;
   BufferCategory category = BufferCategory::None;
   PoolKey key = {};
   uint64_t requested_width = 0;
   uint64_t allocated_bytes = 0;
   bool poolable = false;
   bool has_persistent_map = false;
   std::shared_ptr<TextureHeap> placed_heap;
   uint64_t placed_offset = 0;
   uint64_t placed_size = 0;
   std::atomic<bool> checked_out{true};
   std::atomic<bool> used_gpu_va{false};
   std::atomic<int32_t> game_map_depth{0};
   std::atomic<uint32_t> pending_list_uses{0};
   std::atomic<uint64_t> last_used_frame{0};
   std::mutex state_mutex;
   D3D12_RESOURCE_STATES expected_initial_state = D3D12_RESOURCE_STATE_COMMON;
   std::vector<D3D12_RESOURCE_STATES> subresource_states;
   std::vector<bool> subresource_dirty;
   std::mutex fence_mutex;
   std::vector<FenceMark> fences;
};

// Command-list private data tracking pooled resources referenced by copy commands before submission.
struct ListPoolUse
{
   std::shared_ptr<TrackedEntry> entry;
   bool submitted = false;
};

struct ListPoolUses
{
   std::vector<ListPoolUse> uses;
   std::array<ID3D12Resource*, 64> recent = {};

   ~ListPoolUses()
   {
      for (const ListPoolUse& use : uses)
      {
         if (!use.submitted && use.entry)
            use.entry->pending_list_uses.fetch_sub(1, std::memory_order_release);
      }
   }
};

struct DevicePool
{
   const void* device_key = nullptr;
   std::mutex mutex;
   std::unordered_map<PoolKey, std::vector<std::shared_ptr<TrackedEntry>>, PoolKeyHash> free_lists;
   std::deque<std::shared_ptr<TrackedEntry>> retiring;
   std::deque<std::shared_ptr<TrackedEntry>> deferred_releases;
   std::vector<std::shared_ptr<TextureHeap>> texture_heaps;
   uint64_t texture_heap_free_bytes = 0;
   bool prewarm_in_flight = false;
   std::vector<std::weak_ptr<QueueFence>> queues;
   std::array<uint64_t, 5> pooled_bytes_by_cat = {};
   std::atomic<uint64_t> frame_index{0};
   std::atomic<uint32_t> active_gpu_va_count{0};
   std::atomic<uint32_t> active_texture_count{0};
   ComPtr<IDXGIAdapter3> adapter;
   bool adapter_probed = false;
   bool under_pressure = false;
   bool hard_pressure = false;

   // Stats snapshots updated cleanly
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

// Queue private data owning the fence signaled on ExecuteCommandLists.
struct QueuePoolState
{
   std::shared_ptr<DevicePool> device_pool;
   std::shared_ptr<QueueFence> queue_fence = std::make_shared<QueueFence>();

   ~QueuePoolState()
   {
      queue_fence->alive.store(false, std::memory_order_release);
      if (device_pool)
      {
         std::scoped_lock lock(device_pool->mutex);
         std::erase_if(device_pool->queues, [](const std::weak_ptr<QueueFence>& w) { return w.expired(); });
      }
   }
};

struct Shard
{
   std::shared_mutex mutex;
   std::unordered_map<ID3D12Resource*, std::shared_ptr<TrackedEntry>> entries;
};

struct ReaperItem
{
   std::shared_ptr<DevicePool> pool;
   std::shared_ptr<TrackedEntry> entry;
   ComPtr<ID3D12Heap> heap;
   const void* device_key = nullptr;
};

struct PrewarmRequest
{
   std::shared_ptr<DevicePool> pool;
   ComPtr<ID3D12Device> device;
   const void* device_key = nullptr;
   uint32_t creation_node_mask = 1;
   uint32_t visible_node_mask = 1;
};

struct GlobalState
{
   std::array<Shard, SHARD_COUNT> shards;
   std::mutex registry_mutex;
   std::unordered_map<const void*, std::shared_ptr<DevicePool>> devices;
   std::atomic<D3D12::ReleaseFn> orig_release{nullptr};
   std::atomic<D3D12::MapFn> orig_map{nullptr};
   std::atomic<D3D12::UnmapFn> orig_unmap{nullptr};
   std::mutex reaper_mutex;
   std::condition_variable reaper_cv;
   std::condition_variable reaper_idle_cv;
   std::deque<ReaperItem> reaper_queue;
   std::deque<PrewarmRequest> prewarm_queue;
   const void* reaper_active_device = nullptr;
   bool reaper_started = false;
   bool reaper_urgent = false;
};

GlobalState& State()
{
   static GlobalState* state = new GlobalState();
   return *state;
}

Shard& GetShard(const void* resource)
{
   return State().shards[(reinterpret_cast<uintptr_t>(resource) >> 4) & (SHARD_COUNT - 1)];
}

std::shared_ptr<TrackedEntry> FindTracked(ID3D12Resource* resource)
{
   if (!resource)
      return nullptr;
   Shard& shard = GetShard(resource);
   std::shared_lock lock(shard.mutex);
   const auto it = shard.entries.find(resource);
   return it != shard.entries.end() ? it->second : nullptr;
}

void EraseTracked(ID3D12Resource* resource)
{
   if (!resource)
      return;
   Shard& shard = GetShard(resource);
   std::unique_lock lock(shard.mutex);
   shard.entries.erase(resource);
}

std::atomic<uint32_t> g_tracked_texture_count{0};

std::shared_ptr<DevicePool> GetOrCreateDevicePool(ID3D12Device* device)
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
   }
   return slot;
}

std::shared_ptr<DevicePool> FindDevicePool(ID3D12Device* device)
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

bool IsStreamingTextureState(D3D12_RESOURCE_STATES state)
{
   constexpr D3D12_RESOURCE_STATES ALLOWED =
      D3D12_RESOURCE_STATE_COMMON | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_GENERIC_READ |
      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   return (state & ~ALLOWED) == 0;
}

BufferCategory ClassifyPoolResource(const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC& desc,
   D3D12_RESOURCE_STATES initial_state, bool has_clear_value)
{
   if (!heap)
      return BufferCategory::None;
   if (desc.Flags != D3D12_RESOURCE_FLAG_NONE)
      return BufferCategory::None;
   if (heap->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_UNKNOWN || heap->MemoryPoolPreference != D3D12_MEMORY_POOL_UNKNOWN)
      return BufferCategory::None;
   constexpr D3D12_HEAP_FLAGS DISALLOWED_HEAP_FLAGS =
      D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_ALLOW_DISPLAY;
   if ((heap_flags & DISALLOWED_HEAP_FLAGS) != 0)
      return BufferCategory::None;

   const Options& opts = GetOptions();
   if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
   {
      if (desc.Width == 0 || desc.Width > MAX_POOLED_BYTES)
         return BufferCategory::None;
      if (heap->Type == D3D12_HEAP_TYPE_UPLOAD && opts.pool_upload_buffers)
      {
         if (initial_state == D3D12_RESOURCE_STATE_GENERIC_READ)
            return BufferCategory::Upload;
      }
      else if (heap->Type == D3D12_HEAP_TYPE_READBACK && opts.pool_readback_buffers)
      {
         if (initial_state == D3D12_RESOURCE_STATE_COPY_DEST)
            return BufferCategory::Readback;
      }
      else if (heap->Type == D3D12_HEAP_TYPE_DEFAULT && opts.pool_default_buffers)
      {
         if (initial_state == D3D12_RESOURCE_STATE_COMMON || initial_state == D3D12_RESOURCE_STATE_COPY_DEST)
            return BufferCategory::Default;
      }
   }
   else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && opts.pool_streaming_textures && !has_clear_value)
   {
      if (heap->Type == D3D12_HEAP_TYPE_DEFAULT && desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0 &&
          desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN && desc.Width >= 16 && desc.Height >= 16 &&
          IsStreamingTextureState(initial_state))
         return BufferCategory::Texture2D;
   }
   return BufferCategory::None;
}

uint64_t CategoryCapBytes(BufferCategory cat)
{
   const Options& opts = GetOptions();
   switch (cat)
   {
   case BufferCategory::Upload: return uint64_t(opts.max_upload_pool_mb) << 20;
   case BufferCategory::Readback: return uint64_t(opts.max_readback_pool_mb) << 20;
   case BufferCategory::Default: return uint64_t(opts.max_default_pool_mb) << 20;
   case BufferCategory::Texture2D: return uint64_t(opts.max_texture_pool_mb) << 20;
   default: return 0;
   }
}

uint64_t BucketWidth(uint64_t req_width)
{
   return std::max<uint64_t>(MIN_POOLED_BYTES, NextPow2(req_width));
}

PoolKey MakePoolKey(BufferCategory cat, D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES initial_state,
   uint64_t alloc_width)
{
   if (cat == BufferCategory::Texture2D)
   {
      return PoolKey{
         .category = cat,
         .heap_flags = heap_flags,
         .resource_flags = desc.Flags,
         .initial_state = D3D12_RESOURCE_STATE_COMMON,
         .allocated_width = desc.Width,
         .format = desc.Format,
         .height = desc.Height,
         .depth_or_array = desc.DepthOrArraySize,
         .mip_levels = desc.MipLevels,
      };
   }
   return PoolKey{
      .category = cat,
      .heap_flags = heap_flags,
      .resource_flags = desc.Flags,
      .initial_state = initial_state,
      .allocated_width = alloc_width > 0 ? alloc_width : BucketWidth(desc.Width),
   };
}

void RecordMiss(DevicePool& pool, BufferCategory cat)
{
   switch (cat)
   {
   case BufferCategory::Upload: pool.upload_misses.fetch_add(1, std::memory_order_relaxed); break;
   case BufferCategory::Readback: pool.readback_misses.fetch_add(1, std::memory_order_relaxed); break;
   case BufferCategory::Default: pool.default_misses.fetch_add(1, std::memory_order_relaxed); break;
   case BufferCategory::Texture2D: pool.texture_misses.fetch_add(1, std::memory_order_relaxed); break;
   default: break;
   }
}

void RecordHit(DevicePool& pool, BufferCategory cat)
{
   switch (cat)
   {
   case BufferCategory::Upload: pool.upload_hits.fetch_add(1, std::memory_order_relaxed); break;
   case BufferCategory::Readback: pool.readback_hits.fetch_add(1, std::memory_order_relaxed); break;
   case BufferCategory::Default: pool.default_hits.fetch_add(1, std::memory_order_relaxed); break;
   case BufferCategory::Texture2D: pool.texture_hits.fetch_add(1, std::memory_order_relaxed); break;
   default: break;
   }
}

bool IsGpuFree(TrackedEntry& entry)
{
   if (entry.pending_list_uses.load(std::memory_order_acquire) > 0)
      return false;
   std::scoped_lock lock(entry.fence_mutex);
   for (auto it = entry.fences.begin(); it != entry.fences.end();)
   {
      if (!it->queue || !it->queue->alive.load(std::memory_order_acquire))
      {
         it = entry.fences.erase(it);
         continue;
      }
      if (!it->queue->fence || it->queue->fence->GetCompletedValue() < it->value)
         return false;
      it = entry.fences.erase(it);
   }
   return true;
}

void StampEntryFence(TrackedEntry& entry, const std::shared_ptr<QueueFence>& queue, uint64_t value)
{
   std::scoped_lock lock(entry.fence_mutex);
   for (FenceMark& mark : entry.fences)
   {
      if (mark.queue.get() == queue.get())
      {
         mark.value = std::max(mark.value, value);
         return;
      }
   }
   entry.fences.push_back(FenceMark{queue, value});
}

void DestroyPooledResource(const std::shared_ptr<TrackedEntry>& entry)
{
   if (!entry || !entry->resource)
      return;
   Hooks::Scope::Guard scope;
   GlobalState& gs = State();
   if (entry->has_persistent_map)
   {
      if (const D3D12::UnmapFn unmap_fn = gs.orig_unmap.load(std::memory_order_acquire))
         unmap_fn(entry->resource, 0, nullptr);
      else
         entry->resource->Unmap(0, nullptr);
      entry->has_persistent_map = false;
   }
   if (entry->category == BufferCategory::Texture2D && !entry->placed_heap)
      g_tracked_texture_count.fetch_sub(1, std::memory_order_relaxed);
   EraseTracked(entry->resource);
   if (const D3D12::ReleaseFn release_fn = gs.orig_release.load(std::memory_order_acquire))
      release_fn(entry->resource);
   else
      entry->resource->Release();
}

std::shared_ptr<TextureHeap> CreateTextureHeap(ID3D12Device* device, uint32_t creation_node_mask, uint32_t visible_node_mask)
{
   if (!device)
      return nullptr;
   D3D12_HEAP_DESC desc = {};
   desc.SizeInBytes = TEXTURE_HEAP_BYTES;
   desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
   desc.Properties.CreationNodeMask = creation_node_mask;
   desc.Properties.VisibleNodeMask = visible_node_mask;
   desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
   desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;

   ComPtr<ID3D12Heap> heap;
   Hooks::Scope::Guard scope;
   if (FAILED(device->CreateHeap(&desc, IID_PPV_ARGS(&heap))) || !heap)
      return nullptr;

   auto th = std::make_shared<TextureHeap>();
   th->heap = std::move(heap);
   th->total_bytes = TEXTURE_HEAP_BYTES;
   th->creation_node_mask = creation_node_mask;
   th->visible_node_mask = visible_node_mask;
   th->free_ranges.push_back(HeapRange{0, TEXTURE_HEAP_BYTES});
   return th;
}

void DecrementDeferredQueued(DevicePool& pool)
{
   uint32_t prev = pool.deferred_queued.load(std::memory_order_relaxed);
   while (prev > 0 && !pool.deferred_queued.compare_exchange_weak(prev, prev - 1, std::memory_order_relaxed))
   {}
}

void ReaperThreadMain()
{
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
   SetThreadDescription(GetCurrentThread(), L"Luma D3D12 Resource Reaper");
   GlobalState& gs = State();
   for (;;)
   {
      ReaperItem item;
      PrewarmRequest prewarm;
      bool has_item = false;
      bool urgent = false;
      {
         std::unique_lock lock(gs.reaper_mutex);
         gs.reaper_cv.wait(lock, [&] { return !gs.reaper_queue.empty() || !gs.prewarm_queue.empty(); });
         if (!gs.reaper_queue.empty())
         {
            item = std::move(gs.reaper_queue.front());
            gs.reaper_queue.pop_front();
            gs.reaper_active_device = item.device_key ? item.device_key : (item.entry ? item.entry->device_key : nullptr);
            urgent = gs.reaper_urgent || gs.reaper_queue.size() >= 64;
            has_item = true;
         }
         else
         {
            prewarm = std::move(gs.prewarm_queue.front());
            gs.prewarm_queue.pop_front();
            gs.reaper_active_device = prewarm.device_key;
         }
      }

      if (has_item)
      {
         if (item.entry)
         {
            DestroyPooledResource(item.entry);
            if (item.pool)
            {
               DecrementDeferredQueued(*item.pool);
               item.pool->deferred_drained.fetch_add(1, std::memory_order_relaxed);
            }
         }
         else if (item.heap)
         {
            Hooks::Scope::Guard scope;
            item.heap.Reset();
            if (item.pool)
               item.pool->deferred_drained.fetch_add(1, std::memory_order_relaxed);
         }
      }
      else if (prewarm.pool && prewarm.device)
      {
         std::shared_ptr<TextureHeap> th = CreateTextureHeap(prewarm.device.Get(), prewarm.creation_node_mask, prewarm.visible_node_mask);
         bool keep = false;
         if (th)
         {
            std::scoped_lock plock(prewarm.pool->mutex);
            if (!prewarm.pool->hard_pressure && IsActive())
            {
               th->last_used_frame = prewarm.pool->frame_index.load(std::memory_order_relaxed);
               prewarm.pool->texture_heap_free_bytes += th->total_bytes;
               prewarm.pool->pooled_bytes.fetch_add(th->total_bytes, std::memory_order_relaxed);
               prewarm.pool->pooled_buffers.fetch_add(1, std::memory_order_relaxed);
               prewarm.pool->texture_heaps.push_back(std::move(th));
               keep = true;
            }
            prewarm.pool->prewarm_in_flight = false;
         }
         else
         {
            std::scoped_lock plock(prewarm.pool->mutex);
            prewarm.pool->prewarm_in_flight = false;
         }
         if (!keep && th)
         {
            Hooks::Scope::Guard scope;
            th->heap.Reset();
         }
      }

      {
         std::scoped_lock lock(gs.reaper_mutex);
         gs.reaper_active_device = nullptr;
         if (gs.reaper_queue.empty())
            gs.reaper_urgent = false;
      }
      gs.reaper_idle_cv.notify_all();

      if (has_item && !urgent)
         Sleep(1);
   }
}

void EnqueueReaper(const std::shared_ptr<DevicePool>& pool, std::deque<std::shared_ptr<TrackedEntry>>& items, bool urgent)
{
   if (items.empty())
      return;
   GlobalState& gs = State();
   {
      std::scoped_lock lock(gs.reaper_mutex);
      if (!gs.reaper_started)
      {
         gs.reaper_started = true;
         std::thread(&ReaperThreadMain).detach();
      }
      for (std::shared_ptr<TrackedEntry>& e : items)
      {
         const void* dk = e ? e->device_key : (pool ? pool->device_key : nullptr);
         gs.reaper_queue.push_back(ReaperItem{.pool = pool, .entry = std::move(e), .device_key = dk});
      }
      items.clear();
      gs.reaper_urgent = urgent;
   }
   gs.reaper_cv.notify_one();
}

void EnqueueHeapReaper(const std::shared_ptr<DevicePool>& pool, std::vector<ComPtr<ID3D12Heap>>& heaps, bool urgent)
{
   if (heaps.empty())
      return;
   GlobalState& gs = State();
   {
      std::scoped_lock lock(gs.reaper_mutex);
      if (!gs.reaper_started)
      {
         gs.reaper_started = true;
         std::thread(&ReaperThreadMain).detach();
      }
      const void* dk = pool ? pool->device_key : nullptr;
      for (ComPtr<ID3D12Heap>& h : heaps)
         gs.reaper_queue.push_back(ReaperItem{.pool = pool, .heap = std::move(h), .device_key = dk});
      heaps.clear();
      if (urgent)
         gs.reaper_urgent = true;
   }
   gs.reaper_cv.notify_one();
}

void EnqueuePrewarm(const std::shared_ptr<DevicePool>& pool, ID3D12Device* device, uint32_t creation_mask, uint32_t visible_mask)
{
   if (!pool || !device)
      return;
   GlobalState& gs = State();
   {
      std::scoped_lock lock(gs.reaper_mutex);
      if (!gs.reaper_started)
      {
         gs.reaper_started = true;
         std::thread(&ReaperThreadMain).detach();
      }
      gs.prewarm_queue.push_back(PrewarmRequest{
         .pool = pool,
         .device = device,
         .device_key = pool->device_key,
         .creation_node_mask = creation_mask,
         .visible_node_mask = visible_mask,
      });
   }
   gs.reaper_cv.notify_one();
}

void DrainReaperForDevice(const void* device_key, std::vector<std::shared_ptr<TrackedEntry>>& out,
   std::vector<ComPtr<ID3D12Heap>>& out_heaps)
{
   GlobalState& gs = State();
   std::unique_lock lock(gs.reaper_mutex);
   for (auto it = gs.reaper_queue.begin(); it != gs.reaper_queue.end();)
   {
      const void* dk = it->device_key ? it->device_key : (it->entry ? it->entry->device_key : nullptr);
      if (dk == device_key)
      {
         if (it->entry)
         {
            if (it->pool)
               DecrementDeferredQueued(*it->pool);
            out.push_back(std::move(it->entry));
         }
         else if (it->heap)
         {
            out_heaps.push_back(std::move(it->heap));
         }
         it = gs.reaper_queue.erase(it);
      }
      else
      {
         ++it;
      }
   }
   for (auto it = gs.prewarm_queue.begin(); it != gs.prewarm_queue.end();)
   {
      if (it->device_key == device_key)
      {
         if (it->pool)
         {
            std::scoped_lock plock(it->pool->mutex);
            it->pool->prewarm_in_flight = false;
         }
         it = gs.prewarm_queue.erase(it);
      }
      else
      {
         ++it;
      }
   }
   gs.reaper_idle_cv.wait(lock, [&] { return gs.reaper_active_device != device_key; });
}

// Caller holds `pool.mutex`.
void AddToFreeListLocked(DevicePool& pool, const std::shared_ptr<TrackedEntry>& entry)
{
   const uint64_t bytes = entry->allocated_bytes;
   const uint64_t cap = CategoryCapBytes(entry->category);
   if (cap > 0 && pool.pooled_bytes_by_cat[size_t(entry->category)] + bytes > cap)
   {
      pool.deferred_releases.push_back(entry);
      pool.deferred_queued.fetch_add(1, std::memory_order_relaxed);
      return;
   }
   entry->last_used_frame.store(pool.frame_index.load(std::memory_order_relaxed), std::memory_order_relaxed);
   pool.free_lists[entry->key].push_back(entry);
   pool.pooled_bytes_by_cat[size_t(entry->category)] += bytes;
   pool.pooled_bytes.fetch_add(bytes, std::memory_order_relaxed);
   pool.pooled_buffers.fetch_add(1, std::memory_order_relaxed);
}

// Caller holds `pool.mutex`.
void RetireReadyLocked(DevicePool& pool, std::vector<std::shared_ptr<TrackedEntry>>& retired_placed)
{
   while (!pool.retiring.empty())
   {
      std::shared_ptr<TrackedEntry>& front = pool.retiring.front();
      if (!IsGpuFree(*front))
         break;
      std::shared_ptr<TrackedEntry> ready = std::move(front);
      pool.retiring.pop_front();
      pool.retiring_buffers.store(uint32_t(pool.retiring.size()), std::memory_order_relaxed);
      if (ready->placed_heap)
         retired_placed.push_back(std::move(ready));
      else
         AddToFreeListLocked(pool, ready);
   }
}

void FinalizeRetiredPlaced(DevicePool& pool, std::vector<std::shared_ptr<TrackedEntry>>& retired_placed)
{
   if (retired_placed.empty())
      return;
   for (const std::shared_ptr<TrackedEntry>& e : retired_placed)
      DestroyPooledResource(e);
   const uint64_t frame = pool.frame_index.load(std::memory_order_relaxed);
   std::scoped_lock lock(pool.mutex);
   for (const std::shared_ptr<TrackedEntry>& e : retired_placed)
   {
      if (e->placed_heap)
      {
         FreeToHeap(*e->placed_heap, e->placed_offset, e->placed_size);
         e->placed_heap->last_used_frame = frame;
         pool.texture_heap_free_bytes += e->placed_size;
         pool.pooled_bytes.fetch_add(e->placed_size, std::memory_order_relaxed);
         e->placed_heap.reset();
      }
   }
   retired_placed.clear();
}

void SnapshotActiveQueues(DevicePool& pool, TrackedEntry& entry)
{
   std::vector<std::shared_ptr<QueueFence>> active;
   {
      std::scoped_lock lock(pool.mutex);
      for (const std::weak_ptr<QueueFence>& weak : pool.queues)
      {
         if (std::shared_ptr<QueueFence> q = weak.lock(); q && q->alive.load(std::memory_order_acquire))
            active.push_back(std::move(q));
      }
   }
   for (const std::shared_ptr<QueueFence>& q : active)
   {
      uint64_t val = 0;
      {
         std::scoped_lock qlock(q->mutex);
         if (q->fence)
            val = q->fence_value;
      }
      if (val > 0)
         StampEntryFence(entry, q, val);
   }
}

struct MemoryPressure
{
   bool soft = false;
   bool hard = false;
};

MemoryPressure CheckMemoryPressure(DevicePool& pool, ID3D12Device* device)
{
   MemoryPressure result;
   MEMORYSTATUSEX mem = {sizeof(MEMORYSTATUSEX)};
   if (GlobalMemoryStatusEx(&mem))
   {
      if (mem.ullAvailPhys < MIN_AVAILABLE_SYSTEM_RAM_BYTES)
         result.soft = true;
      if (mem.ullAvailPhys < HARD_AVAILABLE_SYSTEM_RAM_BYTES)
         result.hard = true;
   }

   if (!pool.adapter_probed && device)
   {
      pool.adapter_probed = true;
      Hooks::Scope::Guard scope;
      const LUID luid = device->GetAdapterLuid();
      ComPtr<IDXGIFactory4> factory;
      if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
      {
         ComPtr<IDXGIAdapter3> adapter3;
         if (SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter3))))
            pool.adapter = std::move(adapter3);
      }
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
} // namespace

namespace D3D12 {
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

void SetOriginalFunctions(ReleaseFn release_fn, MapFn map_fn, UnmapFn unmap_fn)
{
   GlobalState& gs = State();
   if (release_fn)
      gs.orig_release.store(release_fn, std::memory_order_release);
   if (map_fn)
      gs.orig_map.store(map_fn, std::memory_order_release);
   if (unmap_fn)
      gs.orig_unmap.store(unmap_fn, std::memory_order_release);
}

bool TryAcquirePlacedTexture(ID3D12Device* device, const std::shared_ptr<DevicePool>& pool, const D3D12_HEAP_PROPERTIES* heap,
   D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES initial_state, REFIID riid, void** out_resource)
{
   if (heap_flags != D3D12_HEAP_FLAG_NONE)
      return false;

   const uint32_t creation_mask = heap->CreationNodeMask != 0 ? heap->CreationNodeMask : 1u;
   const uint32_t visible_mask = heap->VisibleNodeMask != 0 ? heap->VisibleNodeMask : 1u;
   const UINT alloc_mask = (creation_mask == 1u && visible_mask == 1u) ? 0u : visible_mask;

   D3D12_RESOURCE_ALLOCATION_INFO info = {};
   {
      Hooks::Scope::Guard scope;
      info = device->GetResourceAllocationInfo(alloc_mask, 1, &desc);
   }
   if (info.SizeInBytes == 0 || info.SizeInBytes == UINT64_MAX || info.SizeInBytes > MAX_PLACED_TEXTURE_BYTES ||
       info.Alignment > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
      return false;

   const uint64_t align = std::max<uint64_t>(info.Alignment, desc.Alignment == 0 ? D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT : 4096ull);
   std::shared_ptr<TextureHeap> chosen_heap;
   uint64_t offset = 0;
   bool hit_existing = false;
   bool need_prewarm = false;

   {
      std::vector<std::shared_ptr<TrackedEntry>> retired_placed;
      std::unique_lock lock(pool->mutex);
      RetireReadyLocked(*pool, retired_placed);
      if (!retired_placed.empty())
      {
         lock.unlock();
         FinalizeRetiredPlaced(*pool, retired_placed);
         lock.lock();
      }

      for (const std::shared_ptr<TextureHeap>& h : pool->texture_heaps)
      {
         if (h->creation_node_mask != creation_mask || h->visible_node_mask != visible_mask)
            continue;
         if (AllocFromHeap(*h, info.SizeInBytes, align, offset))
         {
            chosen_heap = h;
            hit_existing = true;
            h->last_used_frame = pool->frame_index.load(std::memory_order_relaxed);
            pool->texture_heap_free_bytes =
               pool->texture_heap_free_bytes >= info.SizeInBytes ? (pool->texture_heap_free_bytes - info.SizeInBytes) : 0;
            pool->pooled_bytes.fetch_sub(info.SizeInBytes, std::memory_order_relaxed);
            break;
         }
      }

      if (!chosen_heap)
      {
         lock.unlock();
         std::shared_ptr<TextureHeap> new_heap = CreateTextureHeap(device, creation_mask, visible_mask);
         if (!new_heap)
            return false;
         if (!AllocFromHeap(*new_heap, info.SizeInBytes, align, offset))
            return false;
         lock.lock();
         new_heap->last_used_frame = pool->frame_index.load(std::memory_order_relaxed);
         const uint64_t added_free = new_heap->total_bytes - info.SizeInBytes;
         pool->texture_heap_free_bytes += added_free;
         pool->pooled_bytes.fetch_add(added_free, std::memory_order_relaxed);
         pool->pooled_buffers.fetch_add(1, std::memory_order_relaxed);
         pool->texture_heaps.push_back(new_heap);
         chosen_heap = std::move(new_heap);
      }

      if (pool->texture_heap_free_bytes < PREWARM_FREE_THRESHOLD_BYTES && !pool->under_pressure && !pool->hard_pressure &&
          !pool->prewarm_in_flight)
      {
         pool->prewarm_in_flight = true;
         need_prewarm = true;
      }
   }

   if (need_prewarm)
      EnqueuePrewarm(pool, device, creation_mask, visible_mask);

   HRESULT hr = E_FAIL;
   ID3D12Resource* res_ptr = nullptr;
   {
      Hooks::Scope::Guard scope;
      hr = device->CreatePlacedResource(chosen_heap->heap.Get(), offset, &desc, initial_state, nullptr, riid, out_resource);
      if (SUCCEEDED(hr) && *out_resource)
      {
         if (riid == __uuidof(ID3D12Resource))
         {
            res_ptr = static_cast<ID3D12Resource*>(*out_resource);
            res_ptr->AddRef();
         }
         else
         {
            ComPtr<ID3D12Resource> base_res;
            if (SUCCEEDED(static_cast<IUnknown*>(*out_resource)->QueryInterface(IID_PPV_ARGS(&base_res))) && base_res)
            {
               res_ptr = base_res.Detach();
            }
            else
            {
               static_cast<IUnknown*>(*out_resource)->Release();
               *out_resource = nullptr;
               hr = E_NOINTERFACE;
            }
         }
      }
   }

   if (FAILED(hr) || !res_ptr)
   {
      static std::atomic<uint32_t> warn_count{0};
      if (warn_count.fetch_add(1, std::memory_order_relaxed) < 5)
      {
         Log::Warning("ResourcePool: CreatePlacedResource failed hr=0x{:08X} ({}x{}, mips={}, fmt={}, descAlign={}, off={}, infoSize={}, infoAlign={})",
            uint32_t(hr), desc.Width, desc.Height, desc.MipLevels, uint32_t(desc.Format), desc.Alignment, offset, info.SizeInBytes, info.Alignment);
      }
      const uint64_t frame = pool->frame_index.load(std::memory_order_relaxed);
      std::scoped_lock lock(pool->mutex);
      FreeToHeap(*chosen_heap, offset, info.SizeInBytes);
      chosen_heap->last_used_frame = frame;
      pool->texture_heap_free_bytes += info.SizeInBytes;
      pool->pooled_bytes.fetch_add(info.SizeInBytes, std::memory_order_relaxed);
      return false;
   }

   auto entry = std::make_shared<TrackedEntry>();
   entry->resource = res_ptr;
   entry->device_key = pool->device_key;
   entry->category = BufferCategory::Texture2D;
   entry->requested_width = desc.Width;
   entry->allocated_bytes = info.SizeInBytes;
   entry->poolable = true;
   entry->placed_heap = std::move(chosen_heap);
   entry->placed_offset = offset;
   entry->placed_size = info.SizeInBytes;
   entry->last_used_frame.store(pool->frame_index.load(std::memory_order_relaxed), std::memory_order_relaxed);

   {
      Shard& shard = GetShard(res_ptr);
      std::unique_lock lock(shard.mutex);
      shard.entries.insert_or_assign(res_ptr, std::move(entry));
   }

   pool->active_texture_count.fetch_add(1, std::memory_order_relaxed);
   if (hit_existing)
      RecordHit(*pool, BufferCategory::Texture2D);
   else
      RecordMiss(*pool, BufferCategory::Texture2D);
   return true;
}

bool TryAcquireCommitted(ID3D12Device* device, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC& desc,
   D3D12_RESOURCE_STATES initial_state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out_resource)
{
   if (!IsActive() || !device || !out_resource)
      return false;
   const BufferCategory cat = ClassifyPoolResource(heap, heap_flags, desc, initial_state, clear != nullptr);
   if (cat == BufferCategory::None)
      return false;

   if (cat == BufferCategory::Texture2D)
   {
      const std::shared_ptr<DevicePool> tex_pool = GetOrCreateDevicePool(device);
      if (tex_pool && TryAcquirePlacedTexture(device, tex_pool, heap, heap_flags, desc, initial_state, riid, out_resource))
         return true;
   }

   const std::shared_ptr<DevicePool> pool = FindDevicePool(device);
   if (!pool)
      return false;

   const PoolKey lookup = MakePoolKey(cat, heap_flags, desc, initial_state, cat == BufferCategory::Texture2D ? desc.Width : BucketWidth(desc.Width));

   std::shared_ptr<TrackedEntry> chosen;
   std::vector<std::shared_ptr<TrackedEntry>> retired_placed;
   {
      std::scoped_lock lock(pool->mutex);
      RetireReadyLocked(*pool, retired_placed);
      const auto it = pool->free_lists.find(lookup);
      if (it != pool->free_lists.end() && !it->second.empty())
      {
         chosen = std::move(it->second.back());
         it->second.pop_back();
         pool->pooled_bytes_by_cat[size_t(cat)] -= chosen->allocated_bytes;
         pool->pooled_bytes.fetch_sub(chosen->allocated_bytes, std::memory_order_relaxed);
         pool->pooled_buffers.fetch_sub(1, std::memory_order_relaxed);
      }
   }
   FinalizeRetiredPlaced(*pool, retired_placed);
   if (!chosen)
      return false;

   Hooks::Scope::Guard scope;
   if (FAILED(chosen->resource->QueryInterface(riid, out_resource)) || !*out_resource)
   {
      std::scoped_lock lock(pool->mutex);
      AddToFreeListLocked(*pool, chosen);
      return false;
   }

   chosen->requested_width = desc.Width;
   chosen->used_gpu_va.store(false, std::memory_order_relaxed);
   chosen->game_map_depth.store(0, std::memory_order_relaxed);
   chosen->last_used_frame.store(pool->frame_index.load(std::memory_order_relaxed), std::memory_order_relaxed);
   if (cat == BufferCategory::Texture2D)
   {
      {
         std::scoped_lock slock(chosen->state_mutex);
         chosen->expected_initial_state = initial_state;
         for (size_t i = 0; i < chosen->subresource_states.size(); ++i)
            chosen->subresource_dirty[i] = (chosen->subresource_states[i] != initial_state);
      }
      pool->active_texture_count.fetch_add(1, std::memory_order_relaxed);
   }
   chosen->checked_out.store(true, std::memory_order_release);
   RecordHit(*pool, cat);
   return true;
}

bool PrepareBucketDesc(const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags, const D3D12_RESOURCE_DESC& desc,
   D3D12_RESOURCE_STATES initial_state, uint64_t& out_bucket_width)
{
   if (!IsActive())
      return false;
   const BufferCategory cat = ClassifyPoolResource(heap, heap_flags, desc, initial_state, false);
   if (cat == BufferCategory::None || cat == BufferCategory::Texture2D)
      return false;
   out_bucket_width = BucketWidth(desc.Width);
   return out_bucket_width != desc.Width;
}

void RegisterCommitted(ID3D12Device* device, ID3D12Resource* resource, const D3D12_HEAP_PROPERTIES* heap, D3D12_HEAP_FLAGS heap_flags,
   const D3D12_RESOURCE_DESC& requested_desc, uint64_t allocated_width, D3D12_RESOURCE_STATES initial_state, bool allow_pool)
{
   if (!IsActive() || !device || !resource)
      return;

   const Options& opts = GetOptions();
   const BufferCategory cat = allow_pool ? ClassifyPoolResource(heap, heap_flags, requested_desc, initial_state, false) : BufferCategory::None;
   const bool poolable = cat != BufferCategory::None;
   if (!poolable && !opts.throttle_releases)
      return;

   const std::shared_ptr<DevicePool> pool = GetOrCreateDevicePool(device);
   if (!pool)
      return;

   Hooks::Scope::Guard scope;
   uint64_t alloc_bytes = 0;
   if (poolable)
   {
      if (cat == BufferCategory::Texture2D)
      {
         const D3D12_RESOURCE_ALLOCATION_INFO info = device->GetResourceAllocationInfo(0, 1, &requested_desc);
         alloc_bytes = info.SizeInBytes;
      }
      else
      {
         alloc_bytes = allocated_width > 0 ? allocated_width : BucketWidth(requested_desc.Width);
      }
   }

   auto entry = std::make_shared<TrackedEntry>();
   entry->resource = resource;
   entry->device_key = pool->device_key;
   entry->category = cat;
   entry->requested_width = requested_desc.Width;
   entry->allocated_bytes = alloc_bytes;
   entry->poolable = poolable;
   entry->last_used_frame.store(pool->frame_index.load(std::memory_order_relaxed), std::memory_order_relaxed);
   if (poolable)
   {
      entry->key = MakePoolKey(cat, heap_flags, requested_desc, initial_state, allocated_width);
      if (cat == BufferCategory::Texture2D)
      {
         const size_t subresources = size_t(std::max<uint16_t>(1, requested_desc.MipLevels)) *
                                     size_t(std::max<uint16_t>(1, requested_desc.DepthOrArraySize));
         entry->expected_initial_state = initial_state;
         entry->subresource_states.assign(subresources, initial_state);
         entry->subresource_dirty.assign(subresources, false);
         pool->active_texture_count.fetch_add(1, std::memory_order_relaxed);
         g_tracked_texture_count.fetch_add(1, std::memory_order_relaxed);
      }
      RecordMiss(*pool, cat);
   }

   resource->AddRef();

   if (poolable && opts.persistent_map && (cat == BufferCategory::Upload || cat == BufferCategory::Readback))
   {
      const D3D12_RANGE empty_range = {0, 0};
      void* mapped = nullptr;
      const MapFn map_fn = State().orig_map.load(std::memory_order_acquire);
      const HRESULT hr = map_fn ? map_fn(resource, 0, &empty_range, &mapped) : resource->Map(0, &empty_range, &mapped);
      entry->has_persistent_map = SUCCEEDED(hr);
   }

   Shard& shard = GetShard(resource);
   std::unique_lock lock(shard.mutex);
   shard.entries.insert_or_assign(resource, std::move(entry));
}

bool OnRelease(ID3D12Resource* resource, ReleaseFn orig_release, ULONG& out_remaining)
{
   const std::shared_ptr<TrackedEntry> entry = FindTracked(resource);
   if (!entry)
      return false;

   const ULONG remaining = orig_release(resource);
   if (remaining > 1)
   {
      out_remaining = remaining - 1;
      return true;
   }
   if (remaining == 0)
   {
      EraseTracked(resource);
      out_remaining = 0;
      return true;
   }

   // Refcount hit 1 (only Luma's pool reference remains).
   if (!entry->checked_out.exchange(false, std::memory_order_acq_rel))
   {
      out_remaining = 0;
      return true;
   }

   const std::shared_ptr<DevicePool> pool = FindDevicePoolByKey(entry->device_key);
   const bool had_gpu_va = entry->used_gpu_va.exchange(false, std::memory_order_acq_rel);
   if (had_gpu_va && pool)
      pool->active_gpu_va_count.fetch_sub(1, std::memory_order_relaxed);
   if (entry->category == BufferCategory::Texture2D && pool)
      pool->active_texture_count.fetch_sub(1, std::memory_order_relaxed);

   const bool active = IsActive();
   if (entry->poolable && entry->placed_heap && pool)
   {
      SnapshotActiveQueues(*pool, *entry);
      if (IsGpuFree(*entry))
      {
         DestroyPooledResource(entry);
         const uint64_t frame = pool->frame_index.load(std::memory_order_relaxed);
         std::scoped_lock lock(pool->mutex);
         FreeToHeap(*entry->placed_heap, entry->placed_offset, entry->placed_size);
         entry->placed_heap->last_used_frame = frame;
         pool->texture_heap_free_bytes += entry->placed_size;
         pool->pooled_bytes.fetch_add(entry->placed_size, std::memory_order_relaxed);
         entry->placed_heap.reset();
      }
      else
      {
         std::scoped_lock lock(pool->mutex);
         pool->retiring.push_back(entry);
         pool->retiring_buffers.store(uint32_t(pool->retiring.size()), std::memory_order_relaxed);
      }
      out_remaining = 0;
      return true;
   }

   if (entry->poolable && active)
   {
      int32_t map_depth = entry->game_map_depth.exchange(0, std::memory_order_acq_rel);
      if (map_depth > 0)
      {
         Hooks::Scope::Guard scope;
         const UnmapFn unmap_fn = State().orig_unmap.load(std::memory_order_acquire);
         while (map_depth-- > 0)
         {
            if (unmap_fn)
               unmap_fn(resource, 0, nullptr);
            else
               resource->Unmap(0, nullptr);
         }
      }
      if ((had_gpu_va || entry->category == BufferCategory::Texture2D || entry->category == BufferCategory::Default) && pool)
         SnapshotActiveQueues(*pool, *entry);

      if (pool)
      {
         const bool ready_now = IsGpuFree(*entry);
         std::scoped_lock lock(pool->mutex);
         if (ready_now)
         {
            AddToFreeListLocked(*pool, entry);
         }
         else
         {
            pool->retiring.push_back(entry);
            pool->retiring_buffers.store(uint32_t(pool->retiring.size()), std::memory_order_relaxed);
         }
         out_remaining = 0;
         return true;
      }
   }

   if (pool && GetOptions().throttle_releases && !pool->hard_pressure && active)
   {
      std::scoped_lock lock(pool->mutex);
      pool->deferred_releases.push_back(entry);
      pool->deferred_queued.fetch_add(1, std::memory_order_relaxed);
      out_remaining = 0;
      return true;
   }

   DestroyPooledResource(entry);
   out_remaining = 0;
   return true;
}

void OnMap(ID3D12Resource* resource, UINT subresource)
{
   if (subresource != 0)
      return;
   if (const std::shared_ptr<TrackedEntry> entry = FindTracked(resource); entry && entry->poolable)
      entry->game_map_depth.fetch_add(1, std::memory_order_relaxed);
}

void OnUnmap(ID3D12Resource* resource, UINT subresource)
{
   if (subresource != 0)
      return;
   if (const std::shared_ptr<TrackedEntry> entry = FindTracked(resource); entry && entry->poolable)
   {
      int32_t prev = entry->game_map_depth.load(std::memory_order_relaxed);
      while (prev > 0 && !entry->game_map_depth.compare_exchange_weak(prev, prev - 1, std::memory_order_relaxed))
      {}
   }
}

void OnGetGPUVirtualAddress(ID3D12Resource* resource)
{
   const std::shared_ptr<TrackedEntry> entry = FindTracked(resource);
   if (!entry || !entry->poolable)
      return;
   if (!entry->used_gpu_va.exchange(true, std::memory_order_acq_rel))
   {
      if (const std::shared_ptr<DevicePool> pool = FindDevicePoolByKey(entry->device_key))
         pool->active_gpu_va_count.fetch_add(1, std::memory_order_relaxed);
   }
}

void SpoofDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC& desc)
{
   const std::shared_ptr<TrackedEntry> entry = FindTracked(resource);
   if (entry && entry->poolable && entry->category != BufferCategory::Texture2D && entry->requested_width > 0 &&
       entry->key.allocated_width != entry->requested_width)
      desc.Width = entry->requested_width;
}

void SpoofDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC1& desc)
{
   const std::shared_ptr<TrackedEntry> entry = FindTracked(resource);
   if (entry && entry->poolable && entry->category != BufferCategory::Texture2D && entry->requested_width > 0 &&
       entry->key.allocated_width != entry->requested_width)
      desc.Width = entry->requested_width;
}

std::span<const D3D12_RESOURCE_BARRIER> PreResourceBarrier([[maybe_unused]] ID3D12GraphicsCommandList* command_list,
   std::span<const D3D12_RESOURCE_BARRIER> barriers)
{
   if (!IsNeeded() || barriers.empty() || g_tracked_texture_count.load(std::memory_order_relaxed) == 0)
      return barriers;

   thread_local std::vector<D3D12_RESOURCE_BARRIER> rewritten;
   bool modified = false;
   const auto ensure_copy = [&](size_t up_to) {
      if (!modified)
      {
         rewritten.assign(barriers.begin(), barriers.begin() + ptrdiff_t(up_to));
         modified = true;
      }
   };

   for (size_t i = 0; i < barriers.size(); ++i)
   {
      const D3D12_RESOURCE_BARRIER& b = barriers[i];
      if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !b.Transition.pResource)
      {
         if (modified)
            rewritten.push_back(b);
         continue;
      }
      const std::shared_ptr<TrackedEntry> entry = FindTracked(b.Transition.pResource);
      if (!entry || entry->category != BufferCategory::Texture2D)
      {
         if (modified)
            rewritten.push_back(b);
         continue;
      }

      std::scoped_lock slock(entry->state_mutex);
      const size_t n = entry->subresource_states.size();
      if (n == 0)
      {
         if (modified)
            rewritten.push_back(b);
         continue;
      }
      const bool is_begin_only = (b.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
      const bool is_end_only = (b.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);

      if (b.Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
      {
         const D3D12_RESOURCE_STATES first_state = entry->subresource_states[0];
         bool uniform = true;
         bool any_dirty = entry->subresource_dirty[0];
         for (size_t s = 1; s < n; ++s)
         {
            if (entry->subresource_states[s] != first_state)
               uniform = false;
            if (entry->subresource_dirty[s])
               any_dirty = true;
         }
         if (!any_dirty && uniform)
         {
            if (!is_begin_only)
            {
               std::fill(entry->subresource_states.begin(), entry->subresource_states.end(), b.Transition.StateAfter);
               std::fill(entry->subresource_dirty.begin(), entry->subresource_dirty.end(), false);
            }
            if (modified)
               rewritten.push_back(b);
         }
         else if (uniform)
         {
            if (!is_end_only && first_state == b.Transition.StateAfter)
            {
               ensure_copy(i);
            }
            else if (!is_end_only && first_state != b.Transition.StateBefore)
            {
               ensure_copy(i);
               D3D12_RESOURCE_BARRIER fixed = b;
               fixed.Transition.StateBefore = first_state;
               rewritten.push_back(fixed);
            }
            else if (modified)
            {
               rewritten.push_back(b);
            }
            if (!is_begin_only)
            {
               std::fill(entry->subresource_states.begin(), entry->subresource_states.end(), b.Transition.StateAfter);
               std::fill(entry->subresource_dirty.begin(), entry->subresource_dirty.end(), false);
            }
            else
            {
               std::fill(entry->subresource_dirty.begin(), entry->subresource_dirty.end(), false);
            }
         }
         else
         {
            ensure_copy(i);
            for (size_t s = 0; s < n; ++s)
            {
               if (entry->subresource_states[s] != b.Transition.StateAfter)
               {
                  D3D12_RESOURCE_BARRIER sub = b;
                  sub.Transition.Subresource = UINT(s);
                  sub.Transition.StateBefore = entry->subresource_states[s];
                  rewritten.push_back(sub);
               }
               if (!is_begin_only)
                  entry->subresource_states[s] = b.Transition.StateAfter;
               entry->subresource_dirty[s] = false;
            }
         }
      }
      else if (b.Transition.Subresource < n)
      {
         const size_t s = size_t(b.Transition.Subresource);
         const D3D12_RESOURCE_STATES actual = entry->subresource_states[s];
         if (entry->subresource_dirty[s] && !is_end_only)
         {
            if (actual == b.Transition.StateAfter)
            {
               ensure_copy(i);
            }
            else if (actual != b.Transition.StateBefore)
            {
               ensure_copy(i);
               D3D12_RESOURCE_BARRIER fixed = b;
               fixed.Transition.StateBefore = actual;
               rewritten.push_back(fixed);
            }
            else if (modified)
            {
               rewritten.push_back(b);
            }
         }
         else if (modified)
         {
            rewritten.push_back(b);
         }
         if (!is_begin_only)
            entry->subresource_states[s] = b.Transition.StateAfter;
         entry->subresource_dirty[s] = false;
      }
      else if (modified)
      {
         rewritten.push_back(b);
      }
   }
   return modified ? std::span<const D3D12_RESOURCE_BARRIER>(rewritten) : barriers;
}

void AddListUse(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, const std::shared_ptr<TrackedEntry>& entry)
{
   ListPoolUses* list_uses = Hooks::Lifetime::GetState<ListPoolUses>(command_list);
   if (!list_uses)
      list_uses = Hooks::Lifetime::SetState<ListPoolUses>(command_list);
   if (!list_uses)
      return;
   const size_t slot = (reinterpret_cast<uintptr_t>(resource) >> 4) % list_uses->recent.size();
   if (list_uses->recent[slot] == resource)
      return;
   list_uses->recent[slot] = resource;
   entry->pending_list_uses.fetch_add(1, std::memory_order_relaxed);
   list_uses->uses.push_back(ListPoolUse{entry, false});
}

void PrepareCopyResource(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, UINT subresource)
{
   if (!command_list || !resource)
      return;
   const std::shared_ptr<TrackedEntry> entry = FindTracked(resource);
   if (!entry || !entry->poolable)
      return;

   if (entry->category == BufferCategory::Texture2D)
   {
      std::vector<D3D12_RESOURCE_BARRIER> pre_barriers;
      {
         std::scoped_lock slock(entry->state_mutex);
         const size_t n = entry->subresource_states.size();
         const size_t begin = subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ? 0 : std::min<size_t>(subresource, n);
         const size_t end = subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ? n : std::min<size_t>(size_t(subresource) + 1, n);
         for (size_t s = begin; s < end; ++s)
         {
            if (entry->subresource_dirty[s])
            {
               if (entry->subresource_states[s] != entry->expected_initial_state)
               {
                  D3D12_RESOURCE_BARRIER b = {};
                  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                  b.Transition.pResource = resource;
                  b.Transition.Subresource = UINT(s);
                  b.Transition.StateBefore = entry->subresource_states[s];
                  b.Transition.StateAfter = entry->expected_initial_state;
                  pre_barriers.push_back(b);
                  entry->subresource_states[s] = entry->expected_initial_state;
               }
               entry->subresource_dirty[s] = false;
            }
         }
      }
      if (!pre_barriers.empty() && command_list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT)
      {
         Hooks::Scope::Guard scope;
         command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());
      }
   }

   AddListUse(command_list, resource, entry);
}

void RecordCommandListUse(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource)
{
   if (!command_list || !resource)
      return;
   const std::shared_ptr<TrackedEntry> entry = FindTracked(resource);
   if (!entry || !entry->poolable)
      return;
   AddListUse(command_list, resource, entry);
}

void ForgetCommandList(ID3D12GraphicsCommandList* command_list)
{
   if (!command_list)
      return;
   if (ListPoolUses* list_uses = Hooks::Lifetime::GetState<ListPoolUses>(command_list))
   {
      for (const ListPoolUse& use : list_uses->uses)
      {
         if (!use.submitted && use.entry)
            use.entry->pending_list_uses.fetch_sub(1, std::memory_order_release);
      }
      list_uses->uses.clear();
      list_uses->recent.fill(nullptr);
   }
}

void OnExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists)
{
   if (!IsNeeded() || !queue || !command_lists || count == 0)
      return;

   std::vector<ListPoolUses*> list_uses_ptrs;
   for (UINT i = 0; i < count; ++i)
   {
      if (!command_lists[i])
         continue;
      if (ListPoolUses* u = Hooks::Lifetime::GetState<ListPoolUses>(command_lists[i]); u && !u->uses.empty())
         list_uses_ptrs.push_back(u);
   }

   Hooks::Scope::Guard scope;
   QueuePoolState* q_state = Hooks::Lifetime::GetState<QueuePoolState>(queue);
   if (!q_state)
   {
      ComPtr<ID3D12Device> dev;
      if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !dev)
         return;
      const std::shared_ptr<DevicePool> pool = FindDevicePool(dev.Get());
      if (!pool)
         return;
      q_state = Hooks::Lifetime::SetState<QueuePoolState>(queue);
      if (!q_state)
         return;
      q_state->device_pool = pool;
      std::scoped_lock lock(pool->mutex);
      pool->queues.push_back(q_state->queue_fence);
   }

   const std::shared_ptr<DevicePool>& pool = q_state->device_pool;
   const bool need_signal = !list_uses_ptrs.empty() ||
      (pool && (pool->active_gpu_va_count.load(std::memory_order_relaxed) > 0 || pool->active_texture_count.load(std::memory_order_relaxed) > 0));
   if (!need_signal)
      return;

   uint64_t signal_val = 0;
   {
      std::scoped_lock qlock(q_state->queue_fence->mutex);
      if (!q_state->queue_fence->fence)
      {
         ComPtr<ID3D12Device> dev;
         if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&q_state->queue_fence->fence))))
            return;
      }
      signal_val = ++q_state->queue_fence->fence_value;
      queue->Signal(q_state->queue_fence->fence.Get(), signal_val);
   }

   for (ListPoolUses* u : list_uses_ptrs)
   {
      for (ListPoolUse& use : u->uses)
      {
         if (use.entry)
            StampEntryFence(*use.entry, q_state->queue_fence, signal_val);
         if (!use.submitted)
         {
            use.submitted = true;
            if (use.entry)
               use.entry->pending_list_uses.fetch_sub(1, std::memory_order_release);
         }
      }
   }
}

void OnPresent(ID3D12Device* device)
{
   if (!IsNeeded() || !device)
      return;
   const std::shared_ptr<DevicePool> pool = FindDevicePool(device);
   if (!pool)
      return;

   const uint64_t frame = pool->frame_index.fetch_add(1, std::memory_order_relaxed) + 1;
   if (frame % PRESSURE_CHECK_INTERVAL_FRAMES == 0)
   {
      const MemoryPressure mp = CheckMemoryPressure(*pool, device);
      pool->under_pressure = mp.soft;
      pool->hard_pressure = mp.hard;
   }
   const bool active = IsActive();
   const bool flush_all = pool->hard_pressure || !active;

   std::deque<std::shared_ptr<TrackedEntry>> to_drain;
   std::vector<std::shared_ptr<TrackedEntry>> retired_placed;
   std::vector<ComPtr<ID3D12Heap>> heaps_to_reap;
   {
      std::scoped_lock lock(pool->mutex);
      RetireReadyLocked(*pool, retired_placed);
   }
   FinalizeRetiredPlaced(*pool, retired_placed);

   {
      std::scoped_lock lock(pool->mutex);
      const Options& opts = GetOptions();
      const uint64_t heap_idle_threshold = pool->under_pressure ? PRESSURE_TEXTURE_EVICT_IDLE_FRAMES : uint64_t(opts.idle_evict_frames);
      for (size_t i = 0; i < pool->texture_heaps.size();)
      {
         const std::shared_ptr<TextureHeap>& h = pool->texture_heaps[i];
         const bool expired = !active || (heap_idle_threshold > 0 && frame - h->last_used_frame >= heap_idle_threshold);
         const bool keep_spare = active && !pool->under_pressure && !expired &&
                                 (pool->texture_heap_free_bytes - h->total_bytes) < PREWARM_FREE_THRESHOLD_BYTES;
         if (h->used_bytes == 0 && expired && !keep_spare)
         {
            pool->texture_heap_free_bytes =
               pool->texture_heap_free_bytes >= h->total_bytes ? (pool->texture_heap_free_bytes - h->total_bytes) : 0;
            pool->pooled_bytes.fetch_sub(h->total_bytes, std::memory_order_relaxed);
            pool->pooled_buffers.fetch_sub(1, std::memory_order_relaxed);
            heaps_to_reap.push_back(std::move(h->heap));
            pool->texture_heaps[i] = std::move(pool->texture_heaps.back());
            pool->texture_heaps.pop_back();
         }
         else
         {
            ++i;
         }
      }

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
         uint64_t remaining_free = pool->texture_heap_free_bytes;
         pool->pooled_bytes.store(remaining_free, std::memory_order_relaxed);
         pool->pooled_buffers.store(uint32_t(pool->texture_heaps.size()), std::memory_order_relaxed);
      }
      else
      {
         const uint64_t idle_threshold = pool->under_pressure ? PRESSURE_EVICT_IDLE_FRAMES : uint64_t(opts.idle_evict_frames);
         if (idle_threshold > 0)
         {
            for (auto& [key, vec] : pool->free_lists)
            {
               const uint64_t cat_idle_threshold = (pool->under_pressure && key.category == BufferCategory::Texture2D)
                  ? PRESSURE_TEXTURE_EVICT_IDLE_FRAMES
                  : idle_threshold;
               for (auto it = vec.begin(); it != vec.end();)
               {
                  if (frame - (*it)->last_used_frame.load(std::memory_order_relaxed) >= cat_idle_threshold)
                  {
                     std::shared_ptr<TrackedEntry> evicted = std::move(*it);
                     *it = std::move(vec.back());
                     vec.pop_back();
                     pool->pooled_bytes_by_cat[size_t(key.category)] -= evicted->allocated_bytes;
                     pool->pooled_bytes.fetch_sub(evicted->allocated_bytes, std::memory_order_relaxed);
                     pool->pooled_buffers.fetch_sub(1, std::memory_order_relaxed);
                     pool->deferred_releases.push_back(std::move(evicted));
                     pool->deferred_queued.fetch_add(1, std::memory_order_relaxed);
                     if (!pool->under_pressure)
                        break; // Trickle 1 idle buffer per frame under normal memory conditions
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

      if (!pool->deferred_releases.empty())
         to_drain.swap(pool->deferred_releases);
   }

   if (to_drain.empty() && heaps_to_reap.empty())
      return;

   const double start_ms = QpcNowMs();
   const bool drain_all = flush_all || !GetOptions().throttle_releases;
   EnqueueReaper(pool, to_drain, drain_all);
   EnqueueHeapReaper(pool, heaps_to_reap, drain_all);
   const float elapsed_ms = float(QpcNowMs() - start_ms);
   float prev_worst = pool->worst_drain_ms.load(std::memory_order_relaxed);
   while (elapsed_ms > prev_worst && !pool->worst_drain_ms.compare_exchange_weak(prev_worst, elapsed_ms, std::memory_order_relaxed))
   {}
}

void FlushDevice(ID3D12Device* device)
{
   const std::shared_ptr<DevicePool> pool = FindDevicePool(device);
   if (!pool)
      return;

   std::vector<std::shared_ptr<TrackedEntry>> to_release;
   std::vector<ComPtr<ID3D12Heap>> heaps_to_release;
   {
      std::scoped_lock lock(pool->mutex);
      while (!pool->deferred_releases.empty())
      {
         to_release.push_back(std::move(pool->deferred_releases.front()));
         pool->deferred_releases.pop_front();
         DecrementDeferredQueued(*pool);
      }

      for (auto& [key, vec] : pool->free_lists)
      {
         for (std::shared_ptr<TrackedEntry>& e : vec)
            to_release.push_back(std::move(e));
      }
      pool->free_lists.clear();
      pool->pooled_bytes_by_cat.fill(0);
      for (size_t i = 0; i < pool->texture_heaps.size();)
      {
         const std::shared_ptr<TextureHeap>& h = pool->texture_heaps[i];
         if (h->used_bytes == 0)
         {
            pool->texture_heap_free_bytes =
               pool->texture_heap_free_bytes >= h->total_bytes ? (pool->texture_heap_free_bytes - h->total_bytes) : 0;
            heaps_to_release.push_back(std::move(h->heap));
            pool->texture_heaps[i] = std::move(pool->texture_heaps.back());
            pool->texture_heaps.pop_back();
         }
         else
         {
            ++i;
         }
      }
      pool->pooled_bytes.store(pool->texture_heap_free_bytes, std::memory_order_relaxed);
      pool->pooled_buffers.store(uint32_t(pool->texture_heaps.size()), std::memory_order_relaxed);
   }

   DrainReaperForDevice(pool->device_key, to_release, heaps_to_release);
   for (const std::shared_ptr<TrackedEntry>& e : to_release)
      DestroyPooledResource(e);
   Hooks::Scope::Guard scope;
   heaps_to_release.clear();
}

void ReleaseDeviceObjects(ID3D12Device* device)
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
   std::vector<ComPtr<ID3D12Heap>> heaps_to_release;
   std::vector<std::shared_ptr<TextureHeap>> owned_heaps;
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
      owned_heaps.swap(pool->texture_heaps);
      pool->texture_heap_free_bytes = 0;
      pool->pooled_bytes.store(0, std::memory_order_relaxed);
      pool->pooled_buffers.store(0, std::memory_order_relaxed);
      pool->retiring_buffers.store(0, std::memory_order_relaxed);
      pool->deferred_queued.store(0, std::memory_order_relaxed);
   }

   DrainReaperForDevice(key, to_release, heaps_to_release);

   // Drop remaining Luma refs on any still-checked-out tracked resources for this device too.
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
      // Only release entries not already released above (if EraseTracked didn't already drop them)
      if (!e->checked_out.load(std::memory_order_acquire))
         continue;
      DestroyPooledResource(e);
   }
   Hooks::Scope::Guard scope;
   heaps_to_release.clear();
   owned_heaps.clear();
}
} // namespace D3D12
} // namespace Pool
} // namespace Resources
} // namespace Luma
