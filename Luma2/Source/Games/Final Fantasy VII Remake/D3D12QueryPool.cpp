#include "D3D12QueryPool.hpp"

#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <safetyhook.hpp>

#include "Log/Log.hpp"

namespace FF7R {
namespace D3D12QueryPool {
namespace {
// Verified FF7R Steam (ff7remake_.exe, End / UE 4.18 D3D12Query.cpp) RVAs
constexpr uintptr_t RVA_QUERY_END_BATCH_START = 0x1F7CE90;  // FD3D12QueryHeap::EndQueryBatchAndResolveQueryData
constexpr uintptr_t RVA_QUERY_END_BATCH_END = 0x1F7D3A0;
constexpr uintptr_t RVA_QUERY_READBACK_START = 0x1F7D3A0;   // FD3D12QueryHeap::GetQueryData / readback
constexpr uintptr_t RVA_QUERY_READBACK_END = 0x1F7D700;
constexpr uintptr_t RVA_CREATE_COMMITTED_RES = 0x1F836D0;   // FD3D12Adapter::CreateCommittedResource
constexpr uintptr_t RVA_REMOVE_QUERY_BATCH = 0x1F8FE50;     // TArray<FD3D12QueryBatchData>::RemoveAt

// Verified struct offsets
constexpr uintptr_t OFF_DESC_WIDTH = 16;                    // D3D12_RESOURCE_DESC::Width
constexpr uintptr_t OFF_RES_REFCOUNT = 8;                   // FD3D12Resource::NumRefs (int32)
constexpr uintptr_t OFF_RES_D3D12_PTR = 32;                 // FD3D12Resource::Resource (ID3D12Resource*)
constexpr uintptr_t OFF_BATCH_ARRAY_HEAP = 96;              // TArray<FD3D12QueryBatchData, TInlineAllocator<2>>::SecondaryData
constexpr uintptr_t BATCH_STRIDE = 48;                      // sizeof(FD3D12QueryBatchData)
constexpr uintptr_t OFF_BATCH_RBUFFER = 16;                 // FD3D12QueryBatchData::RBuffer (FD3D12Resource*)

constexpr uint32_t D3D12_HEAP_TYPE_READBACK_VAL = 3;
constexpr uint64_t MIN_POOLED_WIDTH = 65536;                // 64 KB bucket floor (covers typical query batches)
constexpr uint64_t MAX_POOLED_WIDTH = 4ULL * 1024 * 1024;   // 4 MB sanity cap
constexpr size_t MAX_POOL_BUFFERS = 32;                     // Max idle readback buffers (~2 MB)

struct D3D12RangeRaw
{
   size_t begin = 0;
   size_t end = 0;
};

using MapFn = int32_t(__fastcall*)(uintptr_t d3d12_res, uint32_t subresource, const D3D12RangeRaw* read_range, void** out_data);
using UnmapFn = void(__fastcall*)(uintptr_t d3d12_res, uint32_t subresource, const D3D12RangeRaw* written_range);
using DeleteFD3D12ResFn = void(__fastcall*)(uintptr_t fd3d12_res, uint64_t flags);

struct PooledBuffer
{
   uintptr_t resource = 0;
   uintptr_t adapter = 0;
   uint64_t capacity = 0;
   bool persistently_mapped = false;
};

uintptr_t g_base = 0;
std::atomic<bool> g_enabled{true};

safetyhook::InlineHook g_hook_create_res;
safetyhook::InlineHook g_hook_remove_batch;

std::mutex g_mutex;
std::unordered_map<uintptr_t, PooledBuffer> g_pooled_meta;
std::vector<PooledBuffer> g_free_pool;
#if DEVELOPMENT
uint64_t g_pool_hits = 0;
uint64_t g_pool_allocs = 0;
#endif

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

bool PersistentMapSafe(uintptr_t fd3d12_res)
{
   if (fd3d12_res < 0x10000)
      return false;
   __try
   {
      const uintptr_t d3d_res = *reinterpret_cast<const uintptr_t*>(fd3d12_res + OFF_RES_D3D12_PTR);
      if (d3d_res < 0x10000)
         return false;
      const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(d3d_res);
      if (vtable < 0x10000)
         return false;
      const auto map_fn = *reinterpret_cast<const MapFn*>(vtable + 64); // ID3D12Resource::Map
      if (!map_fn)
         return false;
      const D3D12RangeRaw empty_range{0, 0};
      void* mapped_ptr = nullptr;
      return map_fn(d3d_res, 0, &empty_range, &mapped_ptr) >= 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

void PersistentUnmapSafe(uintptr_t fd3d12_res)
{
   if (fd3d12_res < 0x10000)
      return;
   __try
   {
      const uintptr_t d3d_res = *reinterpret_cast<const uintptr_t*>(fd3d12_res + OFF_RES_D3D12_PTR);
      if (d3d_res < 0x10000)
         return;
      const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(d3d_res);
      if (vtable < 0x10000)
         return;
      const auto unmap_fn = *reinterpret_cast<const UnmapFn*>(vtable + 72); // ID3D12Resource::Unmap
      if (!unmap_fn)
         return;
      const D3D12RangeRaw empty_range{0, 0};
      unmap_fn(d3d_res, 0, &empty_range);
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
   }
}

void ReleasePoolRef(const PooledBuffer& buf)
{
   if (buf.resource < 0x10000)
      return;
   if (buf.persistently_mapped)
      PersistentUnmapSafe(buf.resource);
   if (_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(buf.resource + OFF_RES_REFCOUNT), -1) == 1)
   {
      const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(buf.resource);
      const auto dtor = *reinterpret_cast<const DeleteFD3D12ResFn*>(vtable);
      dtor(buf.resource, 1);
   }
}

int32_t __fastcall Hook_CreateCommittedResource(uintptr_t adapter, uintptr_t desc, uintptr_t heap_props,
   int32_t initial_state, int32_t clear_value_flag, int32_t gpu_mask, uintptr_t clear_value, uintptr_t* out_res)
{
   const uintptr_t caller_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base;
   const bool from_query_heap = (caller_rva >= RVA_QUERY_END_BATCH_START && caller_rva < RVA_QUERY_END_BATCH_END);

   if (!from_query_heap || !g_enabled.load(std::memory_order_relaxed) || desc < 0x10000 || heap_props < 0x10000 || !out_res)
      return g_hook_create_res.fastcall<int32_t>(adapter, desc, heap_props, initial_state, clear_value_flag, gpu_mask, clear_value, out_res);

   const uint32_t heap_type = *reinterpret_cast<const uint32_t*>(heap_props);
   const uint64_t req_width = *reinterpret_cast<const uint64_t*>(desc + OFF_DESC_WIDTH);
   if (heap_type != D3D12_HEAP_TYPE_READBACK_VAL || req_width == 0 || req_width > MAX_POOLED_WIDTH)
      return g_hook_create_res.fastcall<int32_t>(adapter, desc, heap_props, initial_state, clear_value_flag, gpu_mask, clear_value, out_res);

   // 1. Try to reuse an idle readback buffer from the pool (smallest fit >= req_width).
   {
      const std::lock_guard lock(g_mutex);
      size_t best_idx = g_free_pool.size();
      uint64_t best_cap = UINT64_MAX;
      for (size_t i = 0; i < g_free_pool.size(); ++i)
      {
         const PooledBuffer& entry = g_free_pool[i];
         if (entry.adapter == adapter && entry.capacity >= req_width && entry.capacity < best_cap)
         {
            best_cap = entry.capacity;
            best_idx = i;
         }
      }
      if (best_idx < g_free_pool.size())
      {
         const PooledBuffer entry = g_free_pool[best_idx];
         g_free_pool[best_idx] = g_free_pool.back();
         g_free_pool.pop_back();
#if DEVELOPMENT
         ++g_pool_hits;
#endif
         // Give the UE4 query batch its refcount (1 -> 2; pool keeps its own ref so RemoveAt never destroys it).
         _InterlockedIncrement(reinterpret_cast<volatile long*>(entry.resource + OFF_RES_REFCOUNT));
         *out_res = entry.resource;
         return 0; // S_OK
      }
   }

   // 2. Pool miss: round up to power-of-two (>= 64 KB) so future frames hit the pool cleanly.
   const uint64_t alloc_width = std::max<uint64_t>(MIN_POOLED_WIDTH, NextPow2(req_width));
   *reinterpret_cast<uint64_t*>(desc + OFF_DESC_WIDTH) = alloc_width;
   const int32_t hr = g_hook_create_res.fastcall<int32_t>(adapter, desc, heap_props, initial_state, clear_value_flag, gpu_mask, clear_value, out_res);
   *reinterpret_cast<uint64_t*>(desc + OFF_DESC_WIDTH) = req_width;

   if (hr >= 0 && *out_res >= 0x10000)
   {
      const uintptr_t res = *out_res;
      // Hold 1 extra refcount for our pool so RemoveAt decrements 2 -> 1 without calling ~FD3D12Resource().
      _InterlockedIncrement(reinterpret_cast<volatile long*>(res + OFF_RES_REFCOUNT));
      // Hold 1 persistent Map() ref so nested Map()/Unmap() in D3D12Query.cpp never triggers kernel NtGdiDdDDILock2.
      const bool mapped = PersistentMapSafe(res);

#if DEVELOPMENT
      uint64_t alloc_num = 0;
#endif
      {
         const std::lock_guard lock(g_mutex);
         g_pooled_meta[res] = PooledBuffer{res, adapter, alloc_width, mapped};
#if DEVELOPMENT
         alloc_num = ++g_pool_allocs;
#endif
      }
#if DEVELOPMENT
      if (alloc_num <= 8)
      {
         Luma::Log::Info("[D3D12QueryPool] Allocated pooled readback buffer #{} ({} KB, req={} B, persistent_map={})",
            alloc_num, alloc_width / 1024, req_width, mapped ? 1 : 0);
      }
#endif
   }
   return hr;
}

uintptr_t __fastcall Hook_RemoveQueryBatch(uintptr_t arr, int32_t idx, int32_t count)
{
   const uintptr_t caller_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base;
   const bool from_readback = (caller_rva >= RVA_QUERY_READBACK_START && caller_rva < RVA_QUERY_READBACK_END);

   if (!from_readback || arr < 0x10000 || idx < 0 || count <= 0)
      return g_hook_remove_batch.fastcall<uintptr_t>(arr, idx, count);

   // Collect FD3D12Resource* pointers from the completed batch entries before RemoveAt clears them.
   uintptr_t completed_resources[8] = {};
   const int32_t n = std::min<int32_t>(count, 8);
   const uintptr_t heap_ptr = *reinterpret_cast<const uintptr_t*>(arr + OFF_BATCH_ARRAY_HEAP);
   const uintptr_t data_base = heap_ptr ? heap_ptr : arr;
   for (int32_t i = 0; i < n; ++i)
      completed_resources[i] = *reinterpret_cast<const uintptr_t*>(data_base + BATCH_STRIDE * uintptr_t(idx + i) + OFF_BATCH_RBUFFER);

   // RemoveAt decrements refcount 2 -> 1 for pooled buffers (zero ID3D12Resource::Release!).
   const uintptr_t result = g_hook_remove_batch.fastcall<uintptr_t>(arr, idx, count);

   std::vector<PooledBuffer> to_release;
   {
      const std::lock_guard lock(g_mutex);
      const bool enabled = g_enabled.load(std::memory_order_relaxed);
      for (int32_t i = 0; i < n; ++i)
      {
         const uintptr_t res = completed_resources[i];
         if (res < 0x10000)
            continue;
         auto it = g_pooled_meta.find(res);
         if (it == g_pooled_meta.end())
            continue;
         if (enabled && g_free_pool.size() < MAX_POOL_BUFFERS)
         {
            g_free_pool.push_back(it->second);
         }
         else
         {
            to_release.push_back(it->second);
            g_pooled_meta.erase(it);
         }
      }
   }

   for (const PooledBuffer& buf : to_release)
      ReleasePoolRef(buf);

   return result;
}

bool IsExpectedFF7RExe(HMODULE mod, uintptr_t& out_image_size)
{
   wchar_t path[MAX_PATH] = {};
   if (GetModuleFileNameW(mod, path, MAX_PATH) == 0)
      return false;
   const std::wstring_view sv(path);
   const size_t slash = sv.find_last_of(L"\\/");
   const std::wstring_view filename = (slash != std::wstring_view::npos) ? sv.substr(slash + 1) : sv;
   if (_wcsicmp(std::wstring(filename).c_str(), L"ff7remake_.exe") != 0)
      return false;

   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE)
      return false;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const uint8_t*>(mod) + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE)
      return false;
   out_image_size = nt->OptionalHeader.SizeOfImage;
   return out_image_size > RVA_REMOVE_QUERY_BATCH + 0x100;
}
} // namespace

void SetEnabled(bool enabled)
{
   const bool prev = g_enabled.exchange(enabled, std::memory_order_relaxed);
   if (prev && !enabled)
   {
      std::vector<PooledBuffer> to_release;
#if DEVELOPMENT
      uint64_t hits = 0;
      uint64_t allocs = 0;
#endif
      {
         const std::lock_guard lock(g_mutex);
         to_release = std::move(g_free_pool);
         g_free_pool.clear();
         for (const PooledBuffer& buf : to_release)
            g_pooled_meta.erase(buf.resource);
#if DEVELOPMENT
         hits = g_pool_hits;
         allocs = g_pool_allocs;
#endif
      }
      for (const PooledBuffer& buf : to_release)
         ReleasePoolRef(buf);
#if DEVELOPMENT
      Luma::Log::Info("[D3D12QueryPool] Disabled (released {} idle buffers; totals: allocs={}, hits={})",
         to_release.size(), allocs, hits);
#endif
   }
}

bool IsEnabled()
{
   return g_enabled.load(std::memory_order_relaxed);
}

void Install()
{
   HMODULE exe = GetModuleHandleW(nullptr);
   if (!exe)
      return;

   uintptr_t image_size = 0;
   if (!IsExpectedFF7RExe(exe, image_size))
   {
      Luma::Log::Warning("[D3D12QueryPool] Skipping: unexpected executable or image size");
      return;
   }

   g_base = reinterpret_cast<uintptr_t>(exe);

   if (auto res = safetyhook::InlineHook::create(reinterpret_cast<void*>(g_base + RVA_CREATE_COMMITTED_RES), &Hook_CreateCommittedResource))
   {
      g_hook_create_res = std::move(*res);
   }
   else
   {
      Luma::Log::Warning("[D3D12QueryPool] Failed to hook CreateCommittedResource (+0x{:X})", RVA_CREATE_COMMITTED_RES);
      return;
   }

   if (auto res = safetyhook::InlineHook::create(reinterpret_cast<void*>(g_base + RVA_REMOVE_QUERY_BATCH), &Hook_RemoveQueryBatch))
   {
      g_hook_remove_batch = std::move(*res);
   }
   else
   {
      Luma::Log::Warning("[D3D12QueryPool] Failed to hook RemoveQueryBatch (+0x{:X})", RVA_REMOVE_QUERY_BATCH);
      g_hook_create_res = {};
      return;
   }

   Luma::Log::Info("[D3D12QueryPool] Ready (enabled={}, min_bucket={} KB, max_buffers={})",
      g_enabled.load(), MIN_POOLED_WIDTH / 1024, MAX_POOL_BUFFERS);
}
} // namespace D3D12QueryPool
} // namespace FF7R
