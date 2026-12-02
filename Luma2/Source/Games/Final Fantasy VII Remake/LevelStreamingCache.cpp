#include "LevelStreamingCache.hpp"

#include <Windows.h>
#if DEVELOPMENT
#include <Psapi.h>
#endif
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <safetyhook.hpp>

#include "Log/Log.hpp"
#if DEVELOPMENT
#include "Profile/HitchRecorder.hpp"
#endif

namespace FF7R {
namespace LevelStreamingCache {
namespace {
// Verified FF7R Steam (ff7remake_.exe, End / UE 4.18) RVAs
constexpr uintptr_t RVA_FNAME_GET_ENTRY = 0x1CE88E0;          // FName::GetDisplayNameEntry(const uint32_t*)
constexpr uintptr_t RVA_FMEMORY_FREE = 0x16C0370;             // FMemory::Free(void*)
constexpr uintptr_t RVA_DT_GET_ROW_KEYS = 0x0B61F40;          // Collect all FName row keys from UEndDataTable[3]
constexpr uintptr_t RVA_DT_LEVELSET_ARRAY = 0x5840A10;        // UEndDataTablePlannerLevelSet*[3]
constexpr uintptr_t RVA_UNREGISTER_TIME_LIMIT = 0x53A57A8;    // GLevelStreamingUnregisterComponentsTimeLimit (float, default 0.0)
constexpr uintptr_t RVA_UNREGISTER_GRANULARITY = 0x53A57C0;   // GLevelStreamingComponentsUnregistrationGranularity (int32)
constexpr uintptr_t RVA_END_STREAM_GROUP = 0x16D9700;         // EndLevelLoader core Load/UnloadStreamLevelGroup
constexpr uintptr_t RVA_END_STREAM_LEVELSET = 0x16DF640;      // EndLevelLoader core LoadStreamLevelSet
constexpr uintptr_t RVA_END_LOADER_UNLOAD_WAIT = 0x16DB730;   // EndLevelLoader::Tick unload-wait check (`test al, 4; jz return`)
constexpr uintptr_t RVA_END_LOADER_POST_REMOVE = 0x16DBA76;   // EndLevelLoader::Tick right after `or dword ptr [rax+0B8h], 2`
constexpr uintptr_t RVA_SET_LOADED_LEVEL = 0x300D910;         // ULevelStreaming::SetLoadedLevel(ULevel*)
constexpr uintptr_t RVA_UPDATE_STREAMING = 0x336E410;         // UWorld::UpdateLevelStreaming(UWorld*)
constexpr uintptr_t RVA_UPDATE_STREAMING_INNER = 0x336E010;   // UWorld::UpdateLevelStreamingInner start
constexpr uintptr_t RVA_UPDATE_STREAMING_INNER_END = 0x336E410;
constexpr uintptr_t RVA_ADD_TO_WORLD = 0x336C0C0;             // UWorld::AddToWorld(ULevel*, FTransform&)
constexpr uintptr_t RVA_REMOVE_FROM_WORLD = 0x336C6B0;        // UWorld::RemoveFromWorld(ULevel*, bool)

// Verified struct offsets (ff7remake_.exe)
constexpr uintptr_t OFF_UOBJECT_NAME_PRIVATE = 0x18;          // FName (8 bytes)
constexpr uintptr_t OFF_UOBJECT_OUTER_PRIVATE = 0x20;         // UObject*
constexpr uintptr_t OFF_STREAMING_REMOVE_FLAGS = 0xB8;        // bit 1 (0x2) = bIsRequestingUnloadAndRemoval
constexpr uintptr_t OFF_STREAMING_LOADED_LEVEL = 0x138;       // ULevel*
constexpr uintptr_t OFF_STREAMING_LOADED_PKG_NAME = 0x150;    // FName (8 bytes)
constexpr uintptr_t OFF_ULEVEL_FLAGS = 0x22C;                 // bit 3 (0x8) = bIsVisible
constexpr uintptr_t OFF_DT_FIND_ROW_VTABLE = 592;             // UEndDataTable::FindRow(FName)
constexpr uintptr_t OFF_LEVELSET_ROW_PARENT = 0x08;           // FName parent row (8 bytes)
constexpr uintptr_t OFF_LEVELSET_ROW_ARRAY_DATA = 0x20;       // FName* Layout_Merge list
constexpr uintptr_t OFF_LEVELSET_ROW_ARRAY_NUM = 0x28;        // int32_t count

constexpr uint8_t LEVELSET_SLOT_ENVIRONMENT = 4;
constexpr int32_t PRELOAD_PRIORITY = 10;                      // Lowest priority (active LevelSet = 170, State = 195, Unload = 255)
constexpr int32_t MIN_PRELOAD_ZONE_COUNT = 0;
constexpr int32_t MAX_PRELOAD_ZONE_COUNT = 32;
constexpr int32_t DEFAULT_PRELOAD_ZONE_COUNT = 2;
constexpr int32_t MIN_CACHED_LEVELS = 64;
constexpr int32_t MAX_CACHED_LEVELS = 2048;
constexpr int32_t DEFAULT_MAX_CACHED_LEVELS = 128;
constexpr uint64_t MIN_FREE_RAM_BYTES = 2ULL * 1024 * 1024 * 1024;          // 2 GB headroom for cache
constexpr uint64_t MIN_PRELOAD_FREE_RAM_BYTES = 3ULL * 1024 * 1024 * 1024;  // 3 GB headroom to start new preloads
constexpr uint32_t MAX_MEMORY_LOAD_PCT = 90;
constexpr double PRELOAD_SETTLE_DELAY_MS = 1000.0;            // Wait after active LEVELSET before trickling neighbors
constexpr double PRELOAD_STEP_INTERVAL_MS = 50.0;             // Spacing between async neighbor preload requests
constexpr double PRELOAD_INFLIGHT_TIMEOUT_MS = 2000.0;        // Safety timeout if a split doesn't exist on disk
constexpr float TARGET_UNREGISTER_TIME_LIMIT_MS = 0.5f;       // Enable incremental RemoveFromWorld (vanilla default is 0.0 = disabled)
constexpr int32_t TARGET_UNREGISTER_GRANULARITY = 5;

using GetDisplayNameEntryFn = const uint16_t*(__fastcall*)(const uint32_t*);
using FMemoryFreeFn = void(__fastcall*)(void*);
using DataTableGetRowKeysFn = void(__fastcall*)(void* dt_array_3, void* out_tarray);
using DataTableFindRowFn = uintptr_t(__fastcall*)(uintptr_t dt_obj, uint64_t row_fname);

struct UETArrayRaw
{
   uint64_t* data = nullptr;
   int32_t num = 0;
   int32_t max = 0;
};

uintptr_t g_base = 0;
GetDisplayNameEntryFn g_get_fname_entry = nullptr;
FMemoryFreeFn g_fmemory_free = nullptr;
DataTableGetRowKeysFn g_dt_get_row_keys = nullptr;

std::atomic<bool> g_enabled{true};
std::atomic<int32_t> g_preload_zone_count{DEFAULT_PRELOAD_ZONE_COUNT};
std::atomic<int32_t> g_max_cached_levels{DEFAULT_MAX_CACHED_LEVELS};
std::atomic<bool> g_preload_rebuild_requested{false};

safetyhook::InlineHook g_hook_group;
safetyhook::InlineHook g_hook_levelset;
safetyhook::InlineHook g_hook_set_loaded;
safetyhook::InlineHook g_hook_update_streaming;
safetyhook::InlineHook g_hook_add_to_world;
#if DEVELOPMENT
safetyhook::InlineHook g_hook_remove_from_world;
#endif
safetyhook::MidHook g_mid_unload_wait;
safetyhook::MidHook g_mid_post_remove;

struct CachedEntry
{
   uintptr_t streaming = 0;
   std::string pkg_name;
};

struct PreloadCandidate
{
   uint64_t fname = 0;
   std::string short_name;
};

#if DEVELOPMENT
struct ThrashCounts
{
   uint32_t loads = 0;
   uint32_t unloads = 0;
};
#endif

std::mutex g_mutex;
std::string g_current_area;
std::list<CachedEntry> g_lru_list; // front = most recently held, back = oldest
std::unordered_map<uintptr_t, std::list<CachedEntry>::iterator> g_lru_map;
std::unordered_map<std::string, uintptr_t> g_pkg_to_streaming;
std::unordered_set<uintptr_t> g_evicted; // allowed to unload once on next SetLoadedLevel(nullptr)

// Async neighbor preloader state (guarded by g_mutex)
std::unordered_set<uint64_t> g_last_active_fnames; // most recent slot=4 LEVELSET FNames for live queue rebuilds
std::unordered_set<std::string> g_known_loaded_short_names; // splits already loaded/held in current area
std::unordered_set<std::string> g_failed_preload_short_names; // splits that timed out (non-existent on disk)
std::deque<PreloadCandidate> g_preload_queue;
std::unordered_map<std::string, uint64_t> g_preloading_short_to_fname; // in-flight preloads awaiting SetLoadedLevel -> refcount release
std::string g_inflight_short_name;
double g_last_levelset_ms = 0.0;
double g_last_preload_issue_ms = 0.0;
double g_inflight_start_ms = 0.0;
bool g_preload_batch_active = false;

uint32_t g_ram_check_counter = 0;
float g_orig_unregister_time_limit = 0.f;
int32_t g_orig_unregister_granularity = 5;
bool g_unregister_globals_patched = false;

#if DEVELOPMENT
uint32_t g_total_holds = 0;
uint32_t g_total_hits = 0;
uint32_t g_total_evictions = 0;
uint32_t g_total_flushes = 0;
uint32_t g_total_preloads_issued = 0;
uint32_t g_total_preloads_ready = 0;
std::unordered_map<std::string, ThrashCounts> g_group_counts;
std::unordered_map<std::string, ThrashCounts> g_pkg_counts;
#endif

double NowMs()
{
   static const double inv_freq_ms = [] {
      LARGE_INTEGER freq;
      QueryPerformanceFrequency(&freq);
      return freq.QuadPart > 0 ? (1000.0 / double(freq.QuadPart)) : 0.0;
   }();
   LARGE_INTEGER now;
   QueryPerformanceCounter(&now);
   return double(now.QuadPart) * inv_freq_ms;
}

#if DEVELOPMENT
double TicksToMs(int64_t dt)
{
   static const double inv_freq_ms = [] {
      LARGE_INTEGER freq;
      QueryPerformanceFrequency(&freq);
      return freq.QuadPart > 0 ? (1000.0 / double(freq.QuadPart)) : 0.0;
   }();
   return double(dt) * inv_freq_ms;
}
#endif

// Pure SEH-safe helpers (no C++ objects with destructors).
size_t CopyFNameRaw(uint32_t comparison_index, char* out, size_t cap)
{
   if (!g_get_fname_entry || comparison_index == 0 || !out || cap < 2)
      return 0;

   __try
   {
      uint32_t idx = comparison_index;
      const uint16_t* entry = g_get_fname_entry(&idx);
      if (!entry)
         return 0;

      const uint16_t header = *entry;
      const bool is_wide = (header & 1u) != 0;
      uint32_t len = header >> 6;
      if (len == 0)
         return 0;
      if (len > cap - 1)
         len = uint32_t(cap - 1);

      if (!is_wide)
      {
         const char* src = reinterpret_cast<const char*>(entry + 1);
         std::memcpy(out, src, len);
         out[len] = '\0';
         return len;
      }

      const wchar_t* wsrc = reinterpret_cast<const wchar_t*>(entry + 1);
      for (uint32_t i = 0; i < len; ++i)
      {
         const wchar_t ch = wsrc[i];
         out[i] = (ch >= 0x20 && ch < 0x7F) ? char(ch) : '?';
      }
      out[len] = '\0';
      return len;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      out[0] = '\0';
      return 0;
   }
}

uint32_t ReadU32Safe(uintptr_t addr)
{
   if (addr < 0x10000)
      return 0;
   __try
   {
      return *reinterpret_cast<const uint32_t*>(addr);
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return 0;
   }
}

uint8_t ReadU8Safe(uintptr_t addr)
{
   if (addr < 0x10000)
      return 0;
   __try
   {
      return *reinterpret_cast<const uint8_t*>(addr);
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return 0;
   }
}

uintptr_t ReadPtrSafe(uintptr_t addr)
{
   if (addr < 0x10000)
      return 0;
   __try
   {
      return *reinterpret_cast<const uintptr_t*>(addr);
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return 0;
   }
}

uintptr_t FindRowSafe(uintptr_t dt_obj, uint64_t row_fname)
{
   if (dt_obj < 0x10000 || row_fname == 0)
      return 0;
   __try
   {
      const uintptr_t vtable = *reinterpret_cast<const uintptr_t*>(dt_obj);
      if (vtable < 0x10000)
         return 0;
      const auto fn = *reinterpret_cast<const DataTableFindRowFn*>(vtable + OFF_DT_FIND_ROW_VTABLE);
      if (!fn)
         return 0;
      return fn(dt_obj, row_fname);
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return 0;
   }
}

bool GetRowKeysSafe(void* dt_array_3, UETArrayRaw* out_keys)
{
   if (!g_dt_get_row_keys || !dt_array_3 || !out_keys)
      return false;
   __try
   {
      g_dt_get_row_keys(dt_array_3, out_keys);
      return out_keys->data != nullptr && out_keys->num > 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      out_keys->data = nullptr;
      out_keys->num = 0;
      out_keys->max = 0;
      return false;
   }
}

std::string ReadFName(uint32_t comparison_index)
{
   char buf[256];
   const size_t n = CopyFNameRaw(comparison_index, buf, sizeof(buf));
   return n > 0 ? std::string(buf, n) : std::string("<none>");
}

// Walks UObject::OuterPrivate to outermost UPackage and reads its NamePrivate (same loop as 0x14300D94A).
std::string ReadULevelPackageName(uintptr_t ulevel)
{
   if (ulevel < 0x10000)
      return "<null>";
   uintptr_t cur = ulevel;
   for (int depth = 0; depth < 8; ++depth)
   {
      const uintptr_t outer = ReadPtrSafe(cur + OFF_UOBJECT_OUTER_PRIVATE);
      if (outer < 0x10000)
         break;
      cur = outer;
   }
   const uint32_t idx = ReadU32Safe(cur + OFF_UOBJECT_NAME_PRIVATE);
   return ReadFName(idx);
}

std::string ReadStreamingName(uintptr_t streaming, uintptr_t fallback_level)
{
   if (fallback_level >= 0x10000)
   {
      std::string name = ReadULevelPackageName(fallback_level);
      if (name != "<none>" && name != "<null>")
         return name;
   }
   if (streaming >= 0x10000)
   {
      const uintptr_t loaded = ReadPtrSafe(streaming + OFF_STREAMING_LOADED_LEVEL);
      if (loaded >= 0x10000)
      {
         std::string name = ReadULevelPackageName(loaded);
         if (name != "<none>" && name != "<null>")
            return name;
      }
      const uint32_t pkg_idx = ReadU32Safe(streaming + OFF_STREAMING_LOADED_PKG_NAME);
      if (pkg_idx != 0)
         return ReadFName(pkg_idx);
      const uint32_t obj_idx = ReadU32Safe(streaming + OFF_UOBJECT_NAME_PRIVATE);
      if (obj_idx != 0)
         return ReadFName(obj_idx);
   }
   return "<unknown>";
}

std::string_view ExtractShortName(std::string_view pkg_path)
{
   const size_t slash = pkg_path.find_last_of('/');
   return (slash != std::string_view::npos) ? pkg_path.substr(slash + 1) : pkg_path;
}

// Extracts area prefix from a LevelSet FName like "080-SLU5B_Layout_317-..." -> "080-SLU5B".
std::string_view ExtractAreaFromGroupName(std::string_view name)
{
   const size_t underscore = name.find('_');
   if (underscore == std::string_view::npos || underscore == 0)
      return {};
   return name.substr(0, underscore);
}

// Extracts area prefix from a package path like "/Game/GameContents/Level/Game/Field/080-SLU5B/Layout_Merge/..." -> "080-SLU5B".
std::string_view ExtractAreaFromPackagePath(std::string_view path)
{
   constexpr std::string_view marker = "/Field/";
   const size_t pos = path.find(marker);
   if (pos == std::string_view::npos)
      return {};
   const size_t start = pos + marker.size();
   const size_t end = path.find('/', start);
   if (end == std::string_view::npos || end <= start)
      return {};
   return path.substr(start, end - start);
}

bool IsMemoryPressured(uint64_t min_free_bytes = MIN_FREE_RAM_BYTES)
{
   MEMORYSTATUSEX st = {};
   st.dwLength = sizeof(st);
   if (!GlobalMemoryStatusEx(&st))
      return false;
   return st.ullAvailPhys < min_free_bytes || st.dwMemoryLoad >= MAX_MEMORY_LOAD_PCT;
}

#if DEVELOPMENT
uint64_t GetProcessPrivateRamMB()
{
   PROCESS_MEMORY_COUNTERS_EX pmc = {};
   pmc.cb = sizeof(pmc);
   if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
      return 0;
   return uint64_t(pmc.PrivateUsage) / (1024ULL * 1024ULL);
}
#endif

// Caller holds g_mutex.
bool IsCacheablePackageLocked(std::string_view pkg_name)
{
   if (g_current_area.empty() || g_current_area == "005-TITLB")
      return false;

   // World geometry / lighting / collision / navigation / animation splits
   if (pkg_name.find("/Layout_Merge/") != std::string_view::npos)
   {
      const std::string_view area = ExtractAreaFromPackagePath(pkg_name);
      if (area.empty() || area == "005-TITLB")
         return false;
      return area == g_current_area || area == "000-COMON";
   }

   // NPC / enemy / prop character-spec packages (flushed automatically on area change)
   if (pkg_name.find("/CharaSpec/") != std::string_view::npos)
      return true;

   return false;
}

// Caller holds g_mutex. Moves all cached entries into g_evicted so UE4 unloads them on the next tick.
size_t FlushCacheLocked()
{
   const size_t count = g_lru_map.size();
   for (const auto& entry : g_lru_list)
      g_evicted.insert(entry.streaming);
   g_lru_list.clear();
   g_lru_map.clear();
   g_pkg_to_streaming.clear();
   g_last_active_fnames.clear();
   g_known_loaded_short_names.clear();
   g_failed_preload_short_names.clear();
   g_preload_queue.clear();
   g_preloading_short_to_fname.clear();
   g_inflight_short_name.clear();
   g_preload_batch_active = false;
#if DEVELOPMENT
   if (count > 0)
      ++g_total_flushes;
#endif
   return count;
}

// Caller holds g_mutex.
void EvictOldestLocked(size_t target_size)
{
   while (g_lru_list.size() > target_size)
   {
      const CachedEntry& oldest = g_lru_list.back();
      g_evicted.insert(oldest.streaming);
      g_lru_map.erase(oldest.streaming);
      g_pkg_to_streaming.erase(oldest.pkg_name);
      g_known_loaded_short_names.erase(std::string(ExtractShortName(oldest.pkg_name)));
      g_lru_list.pop_back();
#if DEVELOPMENT
      ++g_total_evictions;
#endif
   }
}

// Filters out optional DataTable sub-layers (_EnvPlan, _Sound, _Effect, _Mod, etc.) that usually
// have no .umap package on disk, keeping real Layout_Merge geometry/lighting/collision/nav/anim splits.
bool IsPreloadableLayoutName(std::string_view name)
{
   if (name.find("_Layout_") == std::string_view::npos)
      return false;
   constexpr std::string_view SKIP_SUFFIXES[] = {
      "_EnvPlan", "_Sound", "_Effect", "_Mod", "_Plan", "_Trigger", "_Camera", "_LightEnv",
   };
   for (std::string_view bad : SKIP_SUFFIXES)
   {
      if (name.ends_with(bad))
         return false;
   }
   return true;
}

// Reads UEndDataTablePlannerLevelSet[0..2] and greedily expands outward from `active_fnames` up to
// `g_preload_zone_count` closest connected LevelSet rows (1-hop neighbors first, then 2-hop, etc.),
// populating g_preload_queue with their unloaded splits in outward distance order.
void BuildNeighborPreloadQueue(const std::string& active_area, const std::unordered_set<uint64_t>& active_fnames)
{
   const int32_t target_zones = g_preload_zone_count.load(std::memory_order_relaxed);
   if (active_area.empty() || active_area == "005-TITLB" || active_fnames.size() < 10)
      return;
   if (!g_enabled.load(std::memory_order_relaxed) || target_zones <= 0)
      return;

   auto* dt_array = reinterpret_cast<uintptr_t*>(g_base + RVA_DT_LEVELSET_ARRAY);
   UETArrayRaw row_keys = {};
   if (!GetRowKeysSafe(dt_array, &row_keys))
      return;

   auto find_row = [dt_array](uint64_t key) -> uintptr_t {
      for (int i = 0; i < 3; ++i)
      {
         const uintptr_t dt = ReadPtrSafe(reinterpret_cast<uintptr_t>(&dt_array[i]));
         if (dt >= 0x10000)
         {
            if (const uintptr_t row = FindRowSafe(dt, key))
               return row;
         }
      }
      return 0;
   };

   auto collect_row_fnames = [&](uintptr_t row, std::vector<uint64_t>& out) {
      if (row < 0x10000)
         return;
      const uintptr_t data = ReadPtrSafe(row + OFF_LEVELSET_ROW_ARRAY_DATA);
      const int32_t num = int32_t(ReadU32Safe(row + OFF_LEVELSET_ROW_ARRAY_NUM));
      const int32_t clamped = std::clamp(num, 0, 256);
      for (int32_t i = 0; i < clamped; ++i)
      {
         const uint64_t fn = ReadPtrSafe(data + uintptr_t(i) * 8);
         if (fn != 0)
            out.push_back(fn);
      }
   };

   // Gather all LevelSet rows whose splits belong to the active area.
   std::vector<std::vector<uint64_t>> area_rows;
   std::vector<uint64_t> row_splits;
   row_splits.reserve(160);

   const int32_t key_count = std::clamp(row_keys.num, 0, 4096);
   for (int32_t i = 0; i < key_count; ++i)
   {
      const uint64_t key = ReadPtrSafe(reinterpret_cast<uintptr_t>(row_keys.data) + uintptr_t(i) * 8);
      if (key == 0)
         continue;

      const uintptr_t row = find_row(key);
      if (row < 0x10000)
         continue;

      row_splits.clear();
      collect_row_fnames(row, row_splits);
      const uint64_t parent_key = ReadPtrSafe(row + OFF_LEVELSET_ROW_PARENT);
      if (parent_key != 0)
         collect_row_fnames(find_row(parent_key), row_splits);

      if (row_splits.size() < 10)
         continue;

      bool matches_area = false;
      for (uint64_t fn : row_splits)
      {
         if (active_fnames.contains(fn))
         {
            matches_area = true;
            break;
         }
         const std::string split_name = ReadFName(uint32_t(fn & 0xFFFFFFFFu));
         const std::string_view area = ExtractAreaFromGroupName(split_name);
         if (!area.empty() && area != "000-COMON")
         {
            matches_area = (area == active_area);
            break;
         }
      }
      if (matches_area)
         area_rows.push_back(row_splits);
   }

   if (row_keys.data && g_fmemory_free)
      g_fmemory_free(row_keys.data);

   // Greedy frontier expansion: each step picks the unselected same-area zone with the highest
   // split overlap against the current frontier (1-hop neighbors first, then 2-hop, etc.).
   std::unordered_set<uint64_t> frontier = active_fnames;
   std::vector<uint8_t> selected(area_rows.size(), 0);
   std::vector<uint64_t> ordered_fnames;
   int32_t zones_selected = 0;

   for (int32_t step = 0; step < target_zones; ++step)
   {
      size_t best_idx = area_rows.size();
      uint32_t best_overlap = 0;
      for (size_t r = 0; r < area_rows.size(); ++r)
      {
         if (selected[r])
            continue;
         uint32_t overlap = 0;
         uint32_t diff_count = 0;
         for (uint64_t fn : area_rows[r])
         {
            if (frontier.contains(fn))
               ++overlap;
            else
               ++diff_count;
         }
         if (diff_count == 0 || overlap == 0)
            continue;
         if (overlap > best_overlap)
         {
            best_overlap = overlap;
            best_idx = r;
         }
      }
      if (best_idx == area_rows.size())
         break;

      selected[best_idx] = 1;
      ++zones_selected;
      for (uint64_t fn : area_rows[best_idx])
      {
         if (frontier.insert(fn).second)
            ordered_fnames.push_back(fn);
      }
   }

   std::deque<PreloadCandidate> next_queue;
#if DEVELOPMENT
   size_t cached_now = 0;
#endif
   {
      const std::lock_guard lock(g_mutex);
      for (uint64_t fn : ordered_fnames)
      {
         const std::string short_name = ReadFName(uint32_t(fn & 0xFFFFFFFFu));
         if (short_name.empty() || short_name == "<none>")
            continue;
         if (!IsPreloadableLayoutName(short_name))
            continue;
         const std::string_view area = ExtractAreaFromGroupName(short_name);
         if (area != active_area && area != "000-COMON")
            continue;
         if (g_known_loaded_short_names.contains(short_name) || g_failed_preload_short_names.contains(short_name) ||
             g_preloading_short_to_fname.contains(short_name))
            continue;
         next_queue.push_back(PreloadCandidate{fn, short_name});
      }
      g_preload_queue = std::move(next_queue);
      g_preload_batch_active = !g_preload_queue.empty();
      g_last_levelset_ms = NowMs();
#if DEVELOPMENT
      cached_now = g_lru_map.size();
#endif
   }

#if DEVELOPMENT
   Luma::Log::Info("[LevelStream] Neighbor preload queue: {} unloaded splits across {}/{} adjacent zones (area='{}', total_rows={}; cached={}/{}, private_ram={} MB)",
      g_preload_queue.size(), zones_selected, target_zones, active_area, area_rows.size(),
      cached_now, g_max_cached_levels.load(std::memory_order_relaxed), GetProcessPrivateRamMB());
#endif
}

void TickAsyncPreloader()
{
   if (!g_enabled.load(std::memory_order_relaxed) || g_preload_zone_count.load(std::memory_order_relaxed) <= 0)
      return;

   if (g_preload_rebuild_requested.exchange(false, std::memory_order_relaxed))
   {
      std::string area;
      std::unordered_set<uint64_t> active_fnames;
      {
         const std::lock_guard lock(g_mutex);
         area = g_current_area;
         active_fnames = g_last_active_fnames;
      }
      if (!area.empty() && !active_fnames.empty())
         BuildNeighborPreloadQueue(area, active_fnames);
   }

   const double now_ms = NowMs();
   const size_t max_cached = size_t(g_max_cached_levels.load(std::memory_order_relaxed));
   PreloadCandidate next_to_issue = {};
   bool should_issue = false;
#if DEVELOPMENT
   bool batch_finished = false;
   size_t cached_now = 0;
#endif

   {
      const std::lock_guard lock(g_mutex);
      if (g_preload_queue.empty())
      {
         if (g_preload_batch_active && g_inflight_short_name.empty())
         {
            g_preload_batch_active = false;
#if DEVELOPMENT
            batch_finished = true;
            cached_now = g_lru_map.size();
#endif
         }
         else
         {
            return;
         }
      }
      else
      {
         if (now_ms - g_last_levelset_ms < PRELOAD_SETTLE_DELAY_MS)
            return;
         if (!g_inflight_short_name.empty())
         {
            if (now_ms - g_inflight_start_ms < PRELOAD_INFLIGHT_TIMEOUT_MS)
               return;
            // Timed out waiting for SetLoadedLevel (split may not exist on disk); remember so we don't retry it.
            g_failed_preload_short_names.insert(g_inflight_short_name);
            g_preloading_short_to_fname.erase(g_inflight_short_name);
            g_inflight_short_name.clear();
         }
         if (now_ms - g_last_preload_issue_ms < PRELOAD_STEP_INTERVAL_MS)
            return;
         if (g_lru_list.size() + 16 >= max_cached)
            return;
         if (IsMemoryPressured(MIN_PRELOAD_FREE_RAM_BYTES))
            return;

         while (!g_preload_queue.empty())
         {
            PreloadCandidate cand = std::move(g_preload_queue.front());
            g_preload_queue.pop_front();
            if (g_known_loaded_short_names.contains(cand.short_name) || g_failed_preload_short_names.contains(cand.short_name) ||
                g_preloading_short_to_fname.contains(cand.short_name))
               continue;
            next_to_issue = std::move(cand);
            g_inflight_short_name = next_to_issue.short_name;
            g_inflight_start_ms = now_ms;
            g_last_preload_issue_ms = now_ms;
            g_preloading_short_to_fname[next_to_issue.short_name] = next_to_issue.fname;
#if DEVELOPMENT
            ++g_total_preloads_issued;
#endif
            should_issue = true;
            break;
         }
      }
   }

#if DEVELOPMENT
   if (batch_finished)
   {
      Luma::Log::Info("[LevelStream] Neighbor preload batch complete (cached={}/{}, preloads={}/{}, hits={}, private_ram={} MB)",
         cached_now, max_cached, g_total_preloads_ready, g_total_preloads_issued, g_total_hits, GetProcessPrivateRamMB());
      return;
   }
#endif

   if (should_issue)
   {
      // Async, lowest priority (10), hidden (bVisible = 0, bHide = 1 so it does not enter the visible scene).
      g_hook_group.fastcall<uint32_t>(PRELOAD_PRIORITY, next_to_issue.fname, uint8_t(1), uint8_t(0), uint8_t(1));
   }
}

uint32_t __fastcall Hook_StreamLevelSet(uint8_t slot, int32_t priority, const void* tarray_fnames, const void* a4)
{
#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   const uint32_t result = g_hook_levelset.fastcall<uint32_t>(slot, priority, tarray_fnames, a4);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif

   std::string detected_area;
#if DEVELOPMENT
   std::string preview_str;
   int32_t count = 0;
#endif
   std::unordered_set<uint64_t> active_fnames;

   if (tarray_fnames)
   {
      const uintptr_t arr = reinterpret_cast<uintptr_t>(tarray_fnames);
      const uintptr_t data = ReadPtrSafe(arr);
      const int32_t elem_count = int32_t(ReadU32Safe(arr + 8));
#if DEVELOPMENT
      count = elem_count;
#endif
      const int32_t scan_limit = std::clamp(elem_count, 0, 256);
      if (slot == LEVELSET_SLOT_ENVIRONMENT)
         active_fnames.reserve(size_t(scan_limit));

      for (int32_t i = 0; i < scan_limit; ++i)
      {
         const uint64_t fn = ReadPtrSafe(data + uintptr_t(i) * 8);
         if (slot == LEVELSET_SLOT_ENVIRONMENT && fn != 0)
            active_fnames.insert(fn);

         const bool need_area = (slot == LEVELSET_SLOT_ENVIRONMENT && detected_area.empty());
#if DEVELOPMENT
         const bool need_preview = (i < 4);
#else
         constexpr bool need_preview = false;
#endif
         if (need_preview || need_area)
         {
            const std::string entry = ReadFName(uint32_t(fn & 0xFFFFFFFFu));
#if DEVELOPMENT
            if (need_preview)
            {
               if (!preview_str.empty())
                  preview_str += ", ";
               preview_str += entry;
            }
#endif
            if (need_area)
            {
               const std::string_view area = ExtractAreaFromGroupName(entry);
               if (!area.empty() && area != "000-COMON")
                  detected_area = std::string(area);
            }
         }
      }
#if DEVELOPMENT
      if (elem_count > 4)
         preview_str += std::format(" (+{} more)", elem_count - 4);
#endif
   }

   if (slot == LEVELSET_SLOT_ENVIRONMENT && !detected_area.empty())
   {
#if DEVELOPMENT
      size_t flushed = 0;
      std::string prev_area;
      bool area_changed = false;
#endif
      {
         const std::lock_guard lock(g_mutex);
         if (g_current_area != detected_area)
         {
#if DEVELOPMENT
            prev_area = g_current_area;
#endif
            g_current_area = detected_area;
            const size_t n = FlushCacheLocked();
#if DEVELOPMENT
            flushed = n;
            area_changed = true;
#else
            (void)n;
#endif
         }
         g_last_active_fnames = active_fnames;
         g_last_levelset_ms = NowMs();
      }
#if DEVELOPMENT
      if (area_changed)
      {
         Luma::Log::Info("[LevelStream] Area '{}' -> '{}' (flushed {} cached levels; totals: holds={}, hits={}, preloads={}/{}, evictions={})",
            prev_area.empty() ? "<init>" : prev_area, detected_area, flushed,
            g_total_holds, g_total_hits, g_total_preloads_ready, g_total_preloads_issued, g_total_evictions);
      }
#endif

      BuildNeighborPreloadQueue(detected_area, active_fnames);
   }

#if DEVELOPMENT
   const std::string detail = std::format("slot={} prio={} count={} [{}]", int(slot), priority, count, preview_str);
   Luma::Profile::HitchRecorder::RecordEvent("level-set-load", _ReturnAddress(), t0, t1, detail);
#endif
   return result;
}

void __fastcall Hook_UpdateLevelStreaming(uintptr_t world)
{
   g_hook_update_streaming.fastcall<void>(world);
   TickAsyncPreloader();
}

int64_t __fastcall Hook_SetLoadedLevel(uintptr_t streaming, uintptr_t new_level)
{
   const uintptr_t old_level = ReadPtrSafe(streaming + OFF_STREAMING_LOADED_LEVEL);
   const uintptr_t caller_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base;
   const bool from_update_streaming = (caller_rva >= RVA_UPDATE_STREAMING_INNER && caller_rva < RVA_UPDATE_STREAMING_INNER_END);

   // Unload request from UWorld::UpdateLevelStreamingInner (level is already hidden via RemoveFromWorld).
   if (new_level == 0 && old_level != 0 && from_update_streaming)
   {
      if (g_enabled.load(std::memory_order_relaxed))
      {
         bool already_held = false;
         bool was_evicted = false;
         {
            const std::lock_guard lock(g_mutex);
            if (g_evicted.erase(streaming) > 0)
               was_evicted = true;
            else if (g_lru_map.contains(streaming))
               already_held = true;
         }

         if (already_held)
            return 0; // Keep resident; skip repeated SetLoadedLevel(nullptr) without spamming logs.

         if (was_evicted)
         {
            // Restore bIsRequestingUnloadAndRemoval so UWorld::UpdateLevelStreaming removes this ULevelStreaming cleanly.
            *reinterpret_cast<uint32_t*>(streaming + OFF_STREAMING_REMOVE_FLAGS) |= 2u;
         }
         else
         {
            const std::string name = ReadStreamingName(streaming, old_level);
            bool hold = false;
            {
               const std::lock_guard lock(g_mutex);
               if (IsCacheablePackageLocked(name))
               {
                  const bool low_ram = ((++g_ram_check_counter & 0xFu) == 1u) && IsMemoryPressured();
                  if (low_ram && !g_lru_list.empty())
                  {
                     EvictOldestLocked(g_lru_list.size() * 3 / 4);
                  }
                  else
                  {
                     g_lru_list.push_front(CachedEntry{streaming, name});
                     g_lru_map[streaming] = g_lru_list.begin();
                     g_pkg_to_streaming[name] = streaming;
                     g_known_loaded_short_names.insert(std::string(ExtractShortName(name)));
#if DEVELOPMENT
                     ++g_total_holds;
#endif
                     const size_t max_cached = size_t(g_max_cached_levels.load(std::memory_order_relaxed));
                     if (g_lru_list.size() > max_cached)
                        EvictOldestLocked(max_cached);
                     hold = true;
                  }
               }
            }
            if (hold)
               return 0;
         }
      }
      else
      {
         const std::lock_guard lock(g_mutex);
         g_evicted.erase(streaming);
         if (auto it = g_lru_map.find(streaming); it != g_lru_map.end())
         {
            g_known_loaded_short_names.erase(std::string(ExtractShortName(it->second->pkg_name)));
            g_pkg_to_streaming.erase(it->second->pkg_name);
            g_lru_list.erase(it->second);
            g_lru_map.erase(it);
         }
      }
   }
   else if (new_level != 0)
   {
      // Real load completing: clear any stale cache/evicted entry for this ULevelStreaming.
      const std::lock_guard lock(g_mutex);
      g_evicted.erase(streaming);
      if (auto it = g_lru_map.find(streaming); it != g_lru_map.end())
      {
         g_pkg_to_streaming.erase(it->second->pkg_name);
         g_lru_list.erase(it->second);
         g_lru_map.erase(it);
      }
   }

   const bool is_load_transition = (new_level != 0 && old_level == 0);
   const bool is_unload_transition = (new_level == 0 && old_level != 0);
   const std::string name = (is_load_transition || is_unload_transition)
      ? ReadStreamingName(streaming, new_level ? new_level : old_level)
      : std::string();

#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   const int64_t result = g_hook_set_loaded.fastcall<int64_t>(streaming, new_level);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif

   // Track loaded short names & release refcount on completed async neighbor preloads so they transition into CACHE HOLD.
   uint64_t preload_release_fname = 0;
   if (is_load_transition && !name.empty())
   {
      const std::string short_name(ExtractShortName(name));
      const std::lock_guard lock(g_mutex);
      g_known_loaded_short_names.insert(short_name);
      if (auto pit = g_preloading_short_to_fname.find(short_name); pit != g_preloading_short_to_fname.end())
      {
         preload_release_fname = pit->second;
         g_preloading_short_to_fname.erase(pit);
         if (g_inflight_short_name == short_name)
            g_inflight_short_name.clear();
#if DEVELOPMENT
         ++g_total_preloads_ready;
#endif
      }
   }
   else if (is_unload_transition && !name.empty())
   {
      const std::lock_guard lock(g_mutex);
      g_known_loaded_short_names.erase(std::string(ExtractShortName(name)));
   }

   if (preload_release_fname != 0)
   {
      // Release our 1 preload refcount asynchronously at lowest priority; our Resident Level Cache catches SetLoadedLevel(nullptr).
      g_hook_group.fastcall<uint32_t>(PRELOAD_PRIORITY, preload_release_fname, uint8_t(0), uint8_t(0), uint8_t(0));
   }

#if DEVELOPMENT
   if (!name.empty())
   {
      const bool is_load = (new_level != 0);
      ThrashCounts counts;
      {
         const std::lock_guard lock(g_mutex);
         auto& entry = g_pkg_counts[name];
         if (is_load)
            ++entry.loads;
         else
            ++entry.unloads;
         counts = entry;
      }
      const std::string detail = std::format("{} (L{} U{})", name, counts.loads, counts.unloads);
      Luma::Profile::HitchRecorder::RecordEvent(is_load ? "level-loaded" : "level-unloaded", _ReturnAddress(), t0, t1, detail);
   }
#endif
   return result;
}

void __fastcall Hook_AddToWorld(uintptr_t world, uintptr_t level, uintptr_t transform)
{
   const bool was_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;
#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   g_hook_add_to_world.fastcall<void>(world, level, transform);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif

   const bool now_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;
   const bool became_visible = (!was_visible && now_visible);

   std::string name;
#if DEVELOPMENT
   bool was_cache_hit = false;
#endif

   if (became_visible)
   {
      name = ReadULevelPackageName(level);
      const std::lock_guard lock(g_mutex);
      if (auto pit = g_pkg_to_streaming.find(name); pit != g_pkg_to_streaming.end())
      {
         const uintptr_t streaming = pit->second;
         if (auto lit = g_lru_map.find(streaming); lit != g_lru_map.end())
         {
            g_lru_list.erase(lit->second);
            g_lru_map.erase(lit);
#if DEVELOPMENT
            was_cache_hit = true;
            ++g_total_hits;
#endif
         }
         g_evicted.erase(streaming);
         g_pkg_to_streaming.erase(pit);
      }
   }

#if DEVELOPMENT
   const double ms = TicksToMs(t1 - t0);
   if (became_visible || ms >= 2.0)
   {
      if (name.empty())
         name = ReadULevelPackageName(level);
      const std::string detail = std::format("{} done={}{}", name, now_visible ? 1 : 0, was_cache_hit ? " [CACHE HIT]" : "");
      Luma::Profile::HitchRecorder::RecordEvent("level-add-to-world", _ReturnAddress(), t0, t1, detail);
   }
#endif
}

uint32_t __fastcall Hook_StreamLevelGroup(int32_t priority, uint64_t group_fname, uint8_t b_load, uint8_t b_visible, uint8_t b_hide)
{
#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   const uint32_t result = g_hook_group.fastcall<uint32_t>(priority, group_fname, b_load, b_visible, b_hide);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
   const std::string name = ReadFName(uint32_t(group_fname & 0xFFFFFFFFu));
   ThrashCounts counts;
   {
      const std::lock_guard lock(g_mutex);
      auto& entry = g_group_counts[name];
      if (b_load)
         ++entry.loads;
      else
         ++entry.unloads;
      counts = entry;
   }

   const std::string detail = std::format("{} prio={} vis={} hide={} (L{} U{})", name, priority, int(b_visible), int(b_hide), counts.loads, counts.unloads);
   Luma::Profile::HitchRecorder::RecordEvent(b_load ? "level-group-load" : "level-group-unload", _ReturnAddress(), t0, t1, detail);
#endif
   return result;
}

#if DEVELOPMENT
void __fastcall Hook_RemoveFromWorld(uintptr_t world, uintptr_t level, uint8_t b_allow_incremental)
{
   const bool was_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
   g_hook_remove_from_world.fastcall<void>(world, level, b_allow_incremental);
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
   const bool now_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;
   const double ms = TicksToMs(t1 - t0);
   if ((was_visible && !now_visible) || ms >= 2.0)
   {
      const std::string name = ReadULevelPackageName(level);
      const std::string detail = std::format("{} done={}", name, !now_visible ? 1 : 0);
      Luma::Profile::HitchRecorder::RecordEvent("level-remove-from-world", _ReturnAddress(), t0, t1, detail);
   }
}
#endif

// At +0x16DB730 inside EndLevelLoader::Tick:
//   rdx = ULevelStreaming*, ecx = flags & 0x20 (bShouldBeLoaded), al = flags.
// When bShouldBeLoaded == 0 and the level is held in our cache, set bit 2 (0x4) in al
// so `test al, 4; jz return` falls through and unblocks LevelSet loading.
void MidHook_EndLevelLoaderUnloadWait(SafetyHookContext& ctx)
{
   if (ctx.rcx != 0)
      return;
   const std::lock_guard lock(g_mutex);
   if (g_lru_map.contains(ctx.rdx))
      ctx.rax |= 4u;
}

// At +0x16DBA76 inside EndLevelLoader::Tick, immediately after `or dword ptr [rax+0B8h], 2`
// (bIsRequestingUnloadAndRemoval = 1). Clear that bit for cached ULevelStreaming objects so
// UWorld::UpdateLevelStreamingInner allows them to be re-shown when returning to the zone.
void MidHook_ClearUnloadAndRemoval(SafetyHookContext& ctx)
{
   if (ctx.rax < 0x10000)
      return;
   const std::lock_guard lock(g_mutex);
   if (g_lru_map.contains(ctx.rax))
      *reinterpret_cast<uint32_t*>(ctx.rax + OFF_STREAMING_REMOVE_FLAGS) &= ~2u;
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
   return out_image_size > RVA_DT_LEVELSET_ARRAY + 0x20;
}
} // namespace

void ApplyIncrementalUnregisterSettings(bool enabled)
{
   if (!g_base)
      return;
   auto* time_limit = reinterpret_cast<float*>(g_base + RVA_UNREGISTER_TIME_LIMIT);
   auto* granularity = reinterpret_cast<int32_t*>(g_base + RVA_UNREGISTER_GRANULARITY);
   if (!g_unregister_globals_patched)
   {
      g_orig_unregister_time_limit = *time_limit;
      g_orig_unregister_granularity = *granularity;
      g_unregister_globals_patched = true;
   }
   if (enabled)
   {
      *time_limit = TARGET_UNREGISTER_TIME_LIMIT_MS;
      *granularity = TARGET_UNREGISTER_GRANULARITY;
   }
   else
   {
      *time_limit = g_orig_unregister_time_limit;
      *granularity = g_orig_unregister_granularity;
   }
}

void SetEnabled(bool enabled)
{
   const bool prev = g_enabled.exchange(enabled, std::memory_order_relaxed);
   if (prev && !enabled)
   {
      ApplyIncrementalUnregisterSettings(false);
      const std::lock_guard lock(g_mutex);
      const size_t flushed = FlushCacheLocked();
#if DEVELOPMENT
      Luma::Log::Info("[LevelStream] Resident level cache disabled (flushed {} cached levels)", flushed);
#else
      (void)flushed;
#endif
   }
   else if (!prev && enabled)
   {
      ApplyIncrementalUnregisterSettings(true);
      if (g_preload_zone_count.load(std::memory_order_relaxed) > 0)
         g_preload_rebuild_requested.store(true, std::memory_order_relaxed);
#if DEVELOPMENT
      Luma::Log::Info("[LevelStream] Resident level cache enabled (max={}, preload_zones={})",
         g_max_cached_levels.load(std::memory_order_relaxed), g_preload_zone_count.load(std::memory_order_relaxed));
#endif
   }
}

bool IsEnabled()
{
   return g_enabled.load(std::memory_order_relaxed);
}

void SetPreloadZoneCount(int32_t count)
{
   const int32_t clamped = std::clamp(count, MIN_PRELOAD_ZONE_COUNT, MAX_PRELOAD_ZONE_COUNT);
   const int32_t prev = g_preload_zone_count.exchange(clamped, std::memory_order_relaxed);
   if (prev == clamped)
      return;

   if (clamped == 0)
   {
      const std::lock_guard lock(g_mutex);
      g_preload_queue.clear();
      g_preload_batch_active = false;
#if DEVELOPMENT
      Luma::Log::Info("[LevelStream] Async adjacent-zone preloading disabled (private_ram={} MB)", GetProcessPrivateRamMB());
#endif
   }
   else
   {
      g_preload_rebuild_requested.store(true, std::memory_order_relaxed);
#if DEVELOPMENT
      Luma::Log::Info("[LevelStream] Async adjacent-zone preload count set to {} (private_ram={} MB)", clamped, GetProcessPrivateRamMB());
#endif
   }
}

int32_t GetPreloadZoneCount()
{
   return g_preload_zone_count.load(std::memory_order_relaxed);
}

void SetMaxCachedLevels(int32_t max_levels)
{
   const int32_t clamped = std::clamp(max_levels, MIN_CACHED_LEVELS, MAX_CACHED_LEVELS);
   const int32_t prev = g_max_cached_levels.exchange(clamped, std::memory_order_relaxed);
   if (prev == clamped)
      return;

#if DEVELOPMENT
   size_t evicted = 0;
   size_t remaining = 0;
#endif
   {
      const std::lock_guard lock(g_mutex);
      const size_t before = g_lru_list.size();
      if (before > size_t(clamped))
      {
         EvictOldestLocked(size_t(clamped));
#if DEVELOPMENT
         evicted = before - g_lru_list.size();
#endif
      }
#if DEVELOPMENT
      remaining = g_lru_list.size();
#endif
   }
#if DEVELOPMENT
   Luma::Log::Info("[LevelStream] Resident cache cap set to {} (cached={}, evicted={}, private_ram={} MB)",
      clamped, remaining, evicted, GetProcessPrivateRamMB());
#endif
}

int32_t GetMaxCachedLevels()
{
   return g_max_cached_levels.load(std::memory_order_relaxed);
}

void Install()
{
   HMODULE exe = GetModuleHandleW(nullptr);
   if (!exe)
      return;

   uintptr_t image_size = 0;
   if (!IsExpectedFF7RExe(exe, image_size))
   {
      Luma::Log::Warning("[LevelStream] Skipping resident level cache: unexpected executable or image size");
      return;
   }

   g_base = reinterpret_cast<uintptr_t>(exe);
   g_get_fname_entry = reinterpret_cast<GetDisplayNameEntryFn>(g_base + RVA_FNAME_GET_ENTRY);
   g_fmemory_free = reinterpret_cast<FMemoryFreeFn>(g_base + RVA_FMEMORY_FREE);
   g_dt_get_row_keys = reinterpret_cast<DataTableGetRowKeysFn>(g_base + RVA_DT_GET_ROW_KEYS);

   auto try_hook = [](safetyhook::InlineHook& slot, uintptr_t rva, void* detour, const char* label) {
      auto res = safetyhook::InlineHook::create(reinterpret_cast<void*>(g_base + rva), detour);
      if (res)
         slot = std::move(*res);
      else
         Luma::Log::Warning("[LevelStream] Failed to hook {} (+0x{:X})", label, rva);
   };

   try_hook(g_hook_group, RVA_END_STREAM_GROUP, &Hook_StreamLevelGroup, "EndLevelLoader::StreamLevelGroup");
   try_hook(g_hook_levelset, RVA_END_STREAM_LEVELSET, &Hook_StreamLevelSet, "EndLevelLoader::StreamLevelSet");
   try_hook(g_hook_set_loaded, RVA_SET_LOADED_LEVEL, &Hook_SetLoadedLevel, "ULevelStreaming::SetLoadedLevel");
   try_hook(g_hook_update_streaming, RVA_UPDATE_STREAMING, &Hook_UpdateLevelStreaming, "UWorld::UpdateLevelStreaming");
   try_hook(g_hook_add_to_world, RVA_ADD_TO_WORLD, &Hook_AddToWorld, "UWorld::AddToWorld");
#if DEVELOPMENT
   try_hook(g_hook_remove_from_world, RVA_REMOVE_FROM_WORLD, &Hook_RemoveFromWorld, "UWorld::RemoveFromWorld");
#endif
   if (auto mid = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + RVA_END_LOADER_UNLOAD_WAIT), &MidHook_EndLevelLoaderUnloadWait))
      g_mid_unload_wait = std::move(*mid);
   else
      Luma::Log::Warning("[LevelStream] Failed to install MidHook at +0x{:X}", RVA_END_LOADER_UNLOAD_WAIT);

   if (auto mid = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + RVA_END_LOADER_POST_REMOVE), &MidHook_ClearUnloadAndRemoval))
      g_mid_post_remove = std::move(*mid);
   else
      Luma::Log::Warning("[LevelStream] Failed to install MidHook at +0x{:X}", RVA_END_LOADER_POST_REMOVE);

   if (g_enabled.load(std::memory_order_relaxed))
      ApplyIncrementalUnregisterSettings(true);

   Luma::Log::Info("[LevelStream] Ready (cache={}, preload_zones={}, max_cached={})",
      g_enabled.load(), g_preload_zone_count.load(), g_max_cached_levels.load());
}
} // namespace LevelStreamingCache
} // namespace FF7R
