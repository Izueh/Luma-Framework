#include "LevelStreaming.hpp"

#include <Windows.h>
#if DEVELOPMENT
#include <Psapi.h>
#endif
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <safetyhook.hpp>

#include "Log/Log.hpp"
#if DEVELOPMENT
#include "Profile/HitchRecorder.hpp"
#endif

#include "EngineStalls.hpp"
#include "PackageSizes.hpp"
#include "SeData.hpp"

// How it works
// - SE picks the active EnvironmentSet X from the floor under the player. X's own row already contains the
//   walkable neighbour zones (visible) and the next ring (loaded hidden). What still hitches is the rest of
//   each neighbour's set: Set(Y) − Set(X), plus Y's State levels and the NPC CharaSpecs placed in Y.
// - Zone graph: Y is adjacent to X when X already loads most of what Y shows (|Visible(Y) ∩ Set(X)| /
//   |Visible(Y)| ≥ CONTAINMENT_MIN, either direction). Only the zones of SE's current scenario take part: the
//   ObjectEnvironmentSets of the active Location chain (SE activates a Location row and every row reached
//   through NextLocation, 0x141150A60), on the StateChange branch SE's own zone proves.
// - Reach: the whole scenario and its NPCs, issued as soon as SE's first zone of the area is known, nearest ring
//   first (re-sorted on every zone change). The only limit is a RAM guard: the headroom SE itself needs (the area's
//   largest zone set, precomputed from the paks in AreaHeadroom.inl) must stay available. When it doesn't, issuing
//   stops and the outermost ring is let go, one ring at a time, until the area changes.
// - Desired: the zones within reach (preloaded, ring 1 first) and their NPCs. Anything in another place after fast
//   travel is let go.
// - The game thread snapshots SE's tables on area change and the live state (X, player/NPC/zone positions)
//   once per second. A worker thread turns that into the zone graph and an ordered plan.
// - The plan is issued through SE's own group loader (hidden, lowest priority). SE's group loader is not
//   refcounted, so when SE later unloads something the plan still wants, the unload is intercepted and the
//   level is held resident (the same mechanism SE's later load/show finds as a "cache hit").
// - Eviction is one level per frame: every unload frees GPU memory, and a batch lands as one big release burst on
//   the RHI thread. Nothing is evicted within an area unless the RAM guard cuts a ring.

namespace FF7R::LevelStreaming {
namespace {
using SeData::FNameKey;
using SeData::Vec3;

// Verified FF7R Steam (ff7remake_.exe) RVAs
constexpr uintptr_t RVA_END_STREAM_GROUP = 0x16D9700;        // EndLevelLoader Load/UnloadStreamLevelGroup(prio, group, load, unvisible, flags)
// `unvisible` is the per-level UnvisibleList byte SE passes for its sets: once loaded, 0 shows the level
// (0x1416CD290), 1 keeps it hidden and 2 hides it partially (0x1416CC870). A later SE request with 0 shows it.
constexpr uintptr_t RVA_END_STREAM_LEVELSET = 0x16DF640;     // EndLevelLoader LoadStreamLevelSet(slot, prio, TArray<FName>*, ...)
// Return address of the environment streamer's (0x14165FCA0) slot-4 LoadStreamLevelSet call. Its level array is
// the +8 member of SE's environment list struct, which holds the EnvironmentSet, the EnvironmentSetWrapper key and
// the PlannerLevelSet names at +0x28/+0x30/+0x38 (filled by 0x141661A90), i.e. array+0x20/+0x28/+0x30.
constexpr uintptr_t RVA_ENV_STREAMER_LEVELSET_RET = 0x1660111;
constexpr uintptr_t OFF_ENV_LIST_NAMES_FROM_ARRAY = 0x20;
constexpr uintptr_t RVA_END_LOADER_UNLOAD_WAIT = 0x16DB730;  // EndLevelLoader::Tick unload-wait check (`test al, 4; jz return`)
constexpr uintptr_t RVA_END_LOADER_POST_REMOVE = 0x16DBA76;  // EndLevelLoader::Tick right after `or dword ptr [rax+0B8h], 2`
constexpr uintptr_t RVA_LOADING_SCREEN_READY = 0x0FF3AD1;    // loading-screen completion check right before SetBoostLoading(false)
constexpr uintptr_t RVA_LOADING_SCREEN_WAIT = 0x0FF5999;     // readiness-check retry target (matches jne at 0x0FF3ACB)
constexpr uintptr_t RVA_SET_LOADED_LEVEL = 0x300D910;        // ULevelStreaming::SetLoadedLevel(ULevel*)
constexpr uintptr_t RVA_UPDATE_STREAMING = 0x336E410;        // UWorld::UpdateLevelStreaming(UWorld*)
constexpr uintptr_t RVA_UPDATE_STREAMING_INNER = 0x336E010;  // UWorld::UpdateLevelStreamingInner start
constexpr uintptr_t RVA_UPDATE_STREAMING_INNER_END = 0x336E410;
constexpr uintptr_t RVA_ADD_TO_WORLD = 0x336C0C0;            // UWorld::AddToWorld(ULevel*, FTransform&)
constexpr uintptr_t RVA_REMOVE_FROM_WORLD = 0x336C6B0;       // UWorld::RemoveFromWorld(ULevel*, bool)

constexpr uintptr_t OFF_UOBJECT_NAME_PRIVATE = 0x18;
constexpr uintptr_t OFF_UOBJECT_OUTER_PRIVATE = 0x20;
constexpr uintptr_t OFF_STREAMING_FLAGS = 0xB0;              // bit 5 (0x20) = bShouldBeLoaded, bit 6 (0x40) = bShouldBeVisible
constexpr uintptr_t OFF_STREAMING_REMOVE_FLAGS = 0xB8;       // bit 1 (0x2) = bIsRequestingUnloadAndRemoval
constexpr uintptr_t OFF_STREAMING_LOADED_LEVEL = 0x138;      // ULevel*
constexpr uintptr_t OFF_STREAMING_LOADED_PKG_NAME = 0x150;   // FName
constexpr uintptr_t OFF_ULEVEL_FLAGS = 0x22C;                // bit 3 (0x8) = bIsVisible

// Level visibility pacing (shared per-frame AddToWorld/RemoveFromWorld time budget).
constexpr uintptr_t RVA_ACTORS_UPDATE_TIME_LIMIT = 0x53A57B0;  // actors-update time limit (ms)
constexpr uintptr_t RVA_UNREGISTER_TIME_LIMIT = 0x53A57A8;     // component-unregister time limit (ms)
constexpr uintptr_t RVA_USE_BG_LEVEL_STREAMING = 0x53A57AC;    // int32 (1 normally, 0 while SE SetBoostLoading 0x1416E3230 is active)
constexpr uintptr_t OFF_WORLD_PENDING_VISIBILITY = 0xA8;       // pending level becoming visible (one level at a time)
constexpr uintptr_t OFF_WORLD_TYPE = 0x8C4;                    // EWorldType (1 = Game, 5 = PIE)
constexpr uintptr_t OFF_WORLD_FLUSH_TYPE = 0x9B8;              // EFlushLevelStreamingType (0 = not flushing)
constexpr uintptr_t OFF_WORLD_FLAGS = 0xA00;                   // bit 6 (0x40) = bMatchStarted

constexpr uint8_t LEVELSET_SLOT_ENVIRONMENT = 4;
constexpr int32_t PRELOAD_PRIORITY = 10;                     // below everything SE issues (env set 170, State 195, specs 128-254)
constexpr size_t ZONE_GROUP_SIZE = 16;                       // EnvironmentSet.LevelList holds 16-slot zone groups
constexpr float NPC_CREATE_RADIUS = 50000.f;                 // SE skips creating objects ≥ 500 m away (0x1411563C0)
constexpr uint64_t NPC_UNKNOWN_BYTES = 24ull << 20;          // logged size of a spec without CharaPop data
constexpr double SETTLE_AFTER_ZONE_CHANGE_MS = 1000.0;       // let SE's own zone load go first
constexpr double ISSUE_INTERVAL_IDLE_MS = 30.0;
constexpr double ISSUE_INTERVAL_MOVING_MS = 65.0;
// Requests handed to UE's async loader at once. Its game-thread work is bounded by its own time limit per frame
// (s.AsyncLoadingTimeLimit) and making levels visible by the visibility budget. Throttle while the player is moving
// so background warmup doesn't compete with traversal; burst during loading screens and when standing still.
constexpr size_t MAX_IN_FLIGHT_MOVING = 2;
constexpr size_t MAX_IN_FLIGHT_IDLE = 8;
constexpr size_t MAX_IN_FLIGHT_BOOST = 24;
constexpr double BOOST_PRELOAD_MAX_MS = 15000.0;
constexpr double PLAYER_MOVING_SPEED_CMS = 10.0;
constexpr double IN_FLIGHT_TIMEOUT_MS = 4000.0;              // group without a package on disk never reports SetLoadedLevel
constexpr double SAMPLE_INTERVAL_MS = 1000.0;                // live state (positions) sample rate
constexpr double TABLE_RETRY_INTERVAL_MS = 3000.0;           // re-scan tables while optional ones are still missing
constexpr uint32_t TABLE_MAX_RETRIES = 5;                      // per area
constexpr double ZONE_FALLBACK_MIN_OVERLAP = 0.5;             // Jaccard, when SE's set name is unknown
constexpr double CONTAINMENT_MIN = 0.8;                       // adjacency: share of Visible(Y) that Set(X) already loads
constexpr float NPC_ZONE_MARGIN = 1000.f;                     // an NPC point within 10 m of a Collision level belongs to it
// Private RAM per byte of serialized package data (.umap/.uasset + .uexp closure), the steepest slope measured in
// 080-SLU5B (fits of private RAM against the loaded closure with preloading on: 1.39-1.90). Turns the precomputed
// headroom (disk bytes) into RAM; the steepest one keeps the guard on the safe side.
constexpr double RAM_PER_DISK_BYTE = 1.9;
constexpr uint32_t RAM_GUARD_STREAK = 16; // consecutive low-RAM checks (~0.5 s) before cutting a ring

// UE FNames are case-insensitive; normalize string keys so DataTable names match cooked package names.
struct AsciiIHash
{
   using is_transparent = void;
   size_t operator()(std::string_view s) const noexcept
   {
      size_t h = 14695981039346656037ull;
      for (unsigned char c : s)
      {
         if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
         h ^= c;
         h *= 1099511628211ull;
      }
      return h;
   }
};
struct AsciiIEqual
{
   using is_transparent = void;
   bool operator()(std::string_view a, std::string_view b) const noexcept
   {
      if (a.size() != b.size())
         return false;
      for (size_t i = 0; i < a.size(); ++i)
      {
         unsigned char ca = static_cast<unsigned char>(a[i]);
         unsigned char cb = static_cast<unsigned char>(b[i]);
         if (ca >= 'A' && ca <= 'Z')
            ca += 'a' - 'A';
         if (cb >= 'A' && cb <= 'Z')
            cb += 'a' - 'A';
         if (ca != cb)
            return false;
      }
      return true;
   }
};
using NameSet = std::unordered_set<std::string, AsciiIHash, AsciiIEqual>;
template <typename V>
using NameMap = std::unordered_map<std::string, V, AsciiIHash, AsciiIEqual>;

// Layout_Merge sub-layers that have no package on disk (group loads for them never complete).
constexpr std::string_view LAYOUT_SKIP_SUFFIXES[] = {"_EnvPlan", "_Sound", "_Effect", "_Mod", "_Plan", "_Trigger", "_Camera", "_LightEnv"};

enum class ItemKind : uint8_t
{
   Layout,
   State,
   CharaSpec,
};

// Data passed between the game thread and the planner worker

struct RawZone
{
   FNameKey key = 0;
   std::vector<FNameKey> levels;      // LevelList incl. the AdditionalEnvironmentSet row
   std::vector<uint8_t> group_hidden; // per 16-slot group (missing entries = visible)
};

struct RawArea
{
   uint64_t generation = 0;
   std::string area;
   std::vector<RawZone> zones;
};

struct Zone
{
   FNameKey key = 0;
   std::vector<FNameKey> all;           // sorted
   std::vector<FNameKey> visible;       // sorted
   std::vector<FNameKey> collision;     // visible "_Collision" groups (used for distance)
};

struct AreaGraph
{
   uint64_t generation = 0;
   std::string area;
   std::vector<Zone> zones;
   std::unordered_map<FNameKey, uint32_t> zone_index;
   std::unordered_map<FNameKey, std::string> names; // every group the plan can reference
   std::vector<std::vector<uint32_t>> adjacent;     // per zone, undirected (see CONTAINMENT_MIN)
};

struct NpcCandidate
{
   FNameKey group = 0;
   std::string short_name;
   float distance = FLT_MAX;
   uint64_t bytes = 0;
   std::vector<FNameKey> collision; // loaded Collision levels its placement lies in (empty = unknown)
};

// A neighbouring zone in SE's current scenario, as SE would stream it (see ResolveScenario).
struct NeighbourInput
{
   FNameKey zone = 0;          // EnvironmentSet row
   FNameKey object = 0;        // ObjectEnvironmentSet row
   std::vector<FNameKey> plv;  // its PlannerLevelSet levels (sorted; empty when unknown)
};

struct PlanInput
{
   std::shared_ptr<const AreaGraph> graph;
   std::vector<FNameKey> active_levels; // SE's slot-4 list (sorted)
   FNameKey active_zone = 0;            // EnvironmentSet row SE is streaming (0 = unknown)
   std::vector<FNameKey> active_plv;    // levels of the PlannerLevelSet SE streams with it (sorted)
   std::vector<NeighbourInput> neighbours; // the scenario's zones; the worker walks the graph through these
   std::vector<float> zone_distance;    // per graph zone, FLT_MAX when unknown
   std::vector<NpcCandidate> npcs;
   int32_t last_zone = -1;
   int32_t prev_zone = -1;
};

struct PlanItem
{
   FNameKey group = 0;
   std::string short_name;
   ItemKind kind = ItemKind::Layout;
   uint8_t ring = 1;
};

struct PlanOutput
{
   uint64_t generation = 0;
   int32_t zone = -1;
   // False when X or its scenario is unknown: the previous keep-set stays (nothing is evicted on a guess).
   bool valid = false;
   size_t ring_limit = SIZE_MAX;             // the RAM guard's ring limit the plan was built for (g_ring_limit)
   bool whole_area = false;                  // every scenario zone is in reach (the guard cut nothing)
   std::vector<std::vector<uint32_t>> rings; // [1..]: zones by hop distance, nearest first; the last ring also holds
                                             // zones the graph doesn't connect
   std::vector<PlanItem> queue;              // in priority order
   NameSet keep;
   size_t levels = 0;
   size_t states = 0;
   size_t npcs = 0;
   uint64_t npc_bytes = 0;
   size_t npcs_elsewhere = 0;
};

// Globals

uintptr_t g_base = 0;

// Groups of an area whose package isn't on disk (SE's name -> path resolver + the pak index). A load request for one never
// completes, so the plan leaves them out. Published by the measurement worker shortly after the area graph is built.
struct MissingLevels
{
   uint64_t generation = 0;
   bool scenario_done = false;
   std::unordered_set<FNameKey> levels;
};
std::mutex g_missing_mutex;
std::shared_ptr<const MissingLevels> g_missing;

std::shared_ptr<const MissingLevels> CurrentMissing(uint64_t generation)
{
   const std::lock_guard lock(g_missing_mutex);
   return g_missing && g_missing->generation == generation ? g_missing : nullptr;
}

// The RAM guard: the farthest ring kept (SIZE_MAX = the whole area). Stepped in by the game thread when the RAM
// available drops below the area's headroom, read by the planner; back to the whole area on area change.
std::atomic<size_t> g_ring_limit{SIZE_MAX};
std::atomic<size_t> g_user_ring_cap{SIZE_MAX};
std::atomic<bool> g_single_next_zone{false};

size_t EffectiveRingLimit()
{
   return std::min(g_ring_limit.load(std::memory_order_relaxed), g_user_ring_cap.load(std::memory_order_relaxed));
}

// Area name -> disk bytes (.umap/.uasset + .uexp closure, each package once) of its largest zone set: an EnvironmentSet
// row with its AdditionalEnvironmentSet levels plus the area's largest PlannerLevelSet, on top of the persistent map.
// Generated offline from the paks (Research/tools/areaheadroom.py); nothing is read from the paks for it at runtime.
struct AreaHeadroomEntry
{
   std::string_view area;
   uint64_t disk_bytes;
};
constexpr AreaHeadroomEntry AREA_HEADROOM[] = {
#include "AreaHeadroom.inl"
};

// RAM to keep available for what SE itself loads that no plan covers (its next zone set, events, battles, a fast
// travel): the area's largest zone set. Areas missing from the table get the largest of any area.
uint64_t HeadroomBytes(std::string_view area)
{
   static const uint64_t largest = [] {
      uint64_t m = 0;
      for (const AreaHeadroomEntry& e : AREA_HEADROOM)
         m = std::max(m, e.disk_bytes);
      return m;
   }();
   uint64_t disk = largest;
   for (const AreaHeadroomEntry& e : AREA_HEADROOM)
   {
      if (e.area == area)
      {
         disk = e.disk_bytes;
         break;
      }
   }
   return uint64_t(double(disk) * RAM_PER_DISK_BYTE);
}

std::atomic<bool> g_enabled{true};
std::atomic<bool> g_pace_visibility{true};

safetyhook::InlineHook g_hook_group;
safetyhook::InlineHook g_hook_levelset;
safetyhook::InlineHook g_hook_set_loaded;
safetyhook::InlineHook g_hook_update_streaming;
safetyhook::InlineHook g_hook_add_to_world;
safetyhook::InlineHook g_hook_remove_from_world;

// Visibility pacing (game thread). By default each AddToWorld/RemoveFromWorld time-slices from its own start,
// so a zone change that shows or hides 50 levels runs them all in one frame. Charging every level against one shared
// frame budget spreads the work across frames.
float* g_actors_time_limit = nullptr;     // nullptr: pacing off (globals didn't look like the cvars)
float* g_unregister_time_limit = nullptr;
int32_t* g_use_bg_streaming = nullptr;
double g_add_cumul_ms = 0.0;
double g_remove_cumul_ms = 0.0;
bool g_current_zone_waiting = false;      // a current-zone level is queued behind the level being made visible
#if DEVELOPMENT
uint32_t g_stat_add_deferred = 0;    // AddToWorld calls put off to a later frame
uint32_t g_stat_remove_deferred = 0;
double g_stat_add_frame_max_ms = 0.0;    // worst per-UpdateLevelStreaming total since the last zone log
double g_stat_remove_frame_max_ms = 0.0;
#endif
safetyhook::MidHook g_mid_unload_wait;
safetyhook::MidHook g_mid_post_remove;
safetyhook::MidHook g_mid_loading_wait;
std::atomic<bool> g_boost_hold_active{false};
std::atomic<double> g_boost_start_ms{-1.0};
#if DEVELOPMENT
size_t g_boost_issued = 0;
#endif

// Shared between hooks (game thread, SE loader callers) - guarded by g_mutex.
std::mutex g_mutex;
std::string g_current_area;
std::vector<FNameKey> g_active_levels;               // SE's current slot-4 environment set (sorted)
std::array<FNameKey, 3> g_active_set_names = {};     // EnvironmentSet(Wrapper) names SE requested it for
NameSet g_active_names;                              // g_active_levels as package short names
NameMap<int32_t> g_se_groups;                        // groups SE itself has asked the group loader to load -> refcount
bool g_active_changed = false;
bool g_area_changed = false;
double g_active_changed_ms = 0.0;
std::unordered_map<uintptr_t, std::string> g_held;   // ULevelStreaming* -> package short name, kept loaded while hidden
NameMap<uintptr_t> g_held_by_name;
std::deque<uintptr_t> g_held_order;                  // oldest first (eviction order)
std::unordered_set<uintptr_t> g_evicted;             // allowed to unload on the next SetLoadedLevel(nullptr)
NameSet g_keep;                                      // plan keep-set (package short names)
NameSet g_loaded;                                    // packages currently loaded (any visibility)
NameMap<uintptr_t> g_loaded_levels;                  // package short name -> ULevel*
NameMap<double> g_in_flight;                         // our preloads awaiting SetLoadedLevel -> issue time
NameMap<FNameKey> g_in_flight_group;
NameSet g_failed;                                    // groups that never loaded (no package)
// Finished preloads are never kept in the world (our group request standing, unvisible=1). SE's unvisible=1 adds the level
// to the world and only hides the actors it tracks (EndActorBaseInterface and a few classes, sub_1416CC870): lights,
// post-process and fog volumes stay live, and SE's per-actor hide state then conflicts with its own set's requests (levels
// "visible" with their actors hidden). That broke lighting and left geometry missing; removed 2026-12-05.
std::vector<FNameKey> g_pending_release; // our group requests to cancel on the next tick (outside the lock)

#if DEVELOPMENT
struct ThrashCounts
{
   uint32_t loads = 0;
   uint32_t unloads = 0;
};
NameMap<ThrashCounts> g_group_counts;
NameMap<ThrashCounts> g_pkg_counts;
uint32_t g_stat_issued = 0;
uint32_t g_stat_ready = 0;
uint32_t g_stat_holds = 0;
uint32_t g_stat_hits = 0;
uint32_t g_stat_evictions = 0;
uint32_t g_stat_timeouts = 0;
#endif

// Game-thread only.
std::shared_ptr<const AreaGraph> g_graph;
std::shared_ptr<const PlanOutput> g_plan;
std::deque<PlanItem> g_queue;
uint64_t g_generation = 0;
double g_last_sample_ms = -1e9;
double g_last_check_ms = 0.0;               // last RAM check / issue round
uint32_t g_ram_low_streak = 0;
std::string g_reach_logged;                 // area whose fully loaded reach was logged
double g_last_table_scan_ms = -1e9;
bool g_tables_complete = false;
uint32_t g_table_scans = 0;
FNameKey g_last_location = 0;
int32_t g_last_matched_zone = -1;
int32_t g_prev_zone = -1;
double g_player_speed_cms = 0.0;
std::unordered_map<uintptr_t, std::pair<Vec3, Vec3>> g_bounds_cache; // ULevel* -> AABB
std::unordered_map<FNameKey, std::optional<Vec3>> g_object_pos_cache; // placement points (per area)
std::unordered_map<std::string, std::pair<FNameKey, uint64_t>> g_spec_cache; // CharaSpecId -> (CharaSpec_ group, bytes)

// Small helpers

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

uint64_t PrivateRamMB()
{
   PROCESS_MEMORY_COUNTERS_EX pmc = {};
   pmc.cb = sizeof(pmc);
   if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
      return 0;
   return uint64_t(pmc.PrivateUsage) >> 20;
}
#endif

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

uint64_t ReadU64Safe(uintptr_t addr)
{
   return uint64_t(ReadPtrSafe(addr));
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

std::string_view ShortName(std::string_view package)
{
   const size_t slash = package.find_last_of('/');
   return slash != std::string_view::npos ? package.substr(slash + 1) : package;
}

// "080-SLU5B_Layout_317-..." -> "080-SLU5B"
std::string_view AreaOfGroup(std::string_view name)
{
   const size_t underscore = name.find('_');
   return (underscore == std::string_view::npos || underscore == 0) ? std::string_view{} : name.substr(0, underscore);
}

// Package name of the outermost UPackage of a ULevel.
std::string LevelPackageName(uintptr_t ulevel)
{
   uintptr_t cur = ulevel;
   for (int depth = 0; depth < 8 && cur >= 0x10000; ++depth)
   {
      const uintptr_t outer = ReadPtrSafe(cur + OFF_UOBJECT_OUTER_PRIVATE);
      if (outer < 0x10000)
         break;
      cur = outer;
   }
   return SeData::ToString(ReadU64Safe(cur + OFF_UOBJECT_NAME_PRIVATE) & 0xFFFFFFFFull);
}

std::string StreamingPackageName(uintptr_t streaming, uintptr_t level)
{
   if (level >= 0x10000)
   {
      std::string name = LevelPackageName(level);
      if (!name.empty())
         return name;
   }
   if (streaming >= 0x10000)
   {
      if (const uintptr_t loaded = ReadPtrSafe(streaming + OFF_STREAMING_LOADED_LEVEL); loaded >= 0x10000)
      {
         std::string name = LevelPackageName(loaded);
         if (!name.empty())
            return name;
      }
      if (const uint64_t pkg = ReadU64Safe(streaming + OFF_STREAMING_LOADED_PKG_NAME) & 0xFFFFFFFFull)
         return SeData::ToString(pkg);
   }
   return {};
}

bool IsLayoutWithPackage(std::string_view name)
{
   if (name.find("_Layout_") == std::string_view::npos)
      return false;
   for (std::string_view suffix : LAYOUT_SKIP_SUFFIXES)
   {
      if (name.ends_with(suffix))
         return false;
   }
   return true;
}

uint64_t AvailablePhysicalRam()
{
   MEMORYSTATUSEX st = {};
   st.dwLength = sizeof(st);
   return GlobalMemoryStatusEx(&st) ? st.ullAvailPhys : 0;
}

bool IsGameplayArea(std::string_view area)
{
   return !area.empty() && area != "005-TITLB";
}

float DistanceToBox(const Vec3& p, const Vec3& min, const Vec3& max)
{
   const float dx = std::max({min.x - p.x, 0.f, p.x - max.x});
   const float dy = std::max({min.y - p.y, 0.f, p.y - max.y});
   const float dz = std::max({min.z - p.z, 0.f, p.z - max.z});
   return std::sqrt(dx * dx + dy * dy + dz * dz);
}

std::vector<FNameKey> SortedDifference(const std::vector<FNameKey>& a, const std::vector<FNameKey>& b)
{
   std::vector<FNameKey> out;
   std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
   return out;
}

void SortUnique(std::vector<FNameKey>& v)
{
   std::sort(v.begin(), v.end());
   v.erase(std::unique(v.begin(), v.end()), v.end());
   if (!v.empty() && v.front() == 0)
      v.erase(v.begin());
}

// Worker thread: graph building and planning (pure data, no game memory except the FName pool)

AreaGraph BuildGraph(const RawArea& raw)
{
   AreaGraph g;
   g.generation = raw.generation;
   g.area = raw.area;
   g.zones.reserve(raw.zones.size());
   for (const RawZone& rz : raw.zones)
   {
      Zone z;
      z.key = rz.key;
      for (size_t i = 0; i < rz.levels.size(); ++i)
      {
         const FNameKey level = rz.levels[i];
         if (level == 0)
            continue;
         z.all.push_back(level);
         const size_t group = i / ZONE_GROUP_SIZE;
         if (group >= rz.group_hidden.size() || rz.group_hidden[group] == 0)
            z.visible.push_back(level);
      }
      SortUnique(z.all);
      SortUnique(z.visible);
      if (z.all.empty())
         continue;
      g.zones.push_back(std::move(z));
   }

   auto name_of = [&g](FNameKey key) -> const std::string& {
      auto [it, inserted] = g.names.try_emplace(key);
      if (inserted)
         it->second = SeData::ToString(key);
      return it->second;
   };
   for (Zone& z : g.zones)
   {
      for (FNameKey level : z.all)
         name_of(level);
      for (FNameKey level : z.visible)
      {
         if (name_of(level).ends_with("_Collision"))
            z.collision.push_back(level);
      }
   }

   for (uint32_t i = 0; i < g.zones.size(); ++i)
      g.zone_index.emplace(g.zones[i].key, i);

   // Adjacency: SE designs Set(X) to hold (mostly hidden) what the player sees on walking into Y, so a zone
   // whose visible levels X already loads is one floor-material switch away. Undirected, so hop distances
   // (and with them preload/evict decisions) don't depend on the direction of travel.
   auto contained = [](const Zone& x, const Zone& y) {
      size_t common = 0;
      auto a = y.visible.begin();
      auto b = x.all.begin();
      while (a != y.visible.end() && b != x.all.end())
      {
         if (*a < *b)
            ++a;
         else if (*b < *a)
            ++b;
         else
         {
            ++common;
            ++a;
            ++b;
         }
      }
      return double(common) >= CONTAINMENT_MIN * double(y.visible.size());
   };
   g.adjacent.resize(g.zones.size());
   for (uint32_t i = 0; i < g.zones.size(); ++i)
   {
      for (uint32_t j = i + 1; j < g.zones.size(); ++j)
      {
         const Zone& a = g.zones[i];
         const Zone& b = g.zones[j];
         if (a.all == b.all || a.visible.empty() || b.visible.empty())
            continue; // identical variants (e.g. VR copies) add nothing to load
         if (contained(a, b) || contained(b, a))
         {
            g.adjacent[i].push_back(j);
            g.adjacent[j].push_back(i);
         }
      }
   }
   return g;
}

int32_t MatchZone(const AreaGraph& g, FNameKey active_zone, const std::vector<FNameKey>& active)
{
   // SE names the EnvironmentSet it streams; its level list is that row after story overrides, so it is only
   // used to match when the name is unknown.
   if (auto it = g.zone_index.find(active_zone); active_zone != 0 && it != g.zone_index.end())
      return int32_t(it->second);
   int32_t best = -1;
   double best_overlap = 0.0;
   for (size_t i = 0; i < g.zones.size(); ++i)
   {
      const auto& all = g.zones[i].all;
      std::vector<FNameKey> common;
      std::set_intersection(all.begin(), all.end(), active.begin(), active.end(), std::back_inserter(common));
      const size_t uni = all.size() + active.size() - common.size();
      const double overlap = uni ? double(common.size()) / double(uni) : 0.0;
      if (overlap > best_overlap)
      {
         best_overlap = overlap;
         best = int32_t(i);
      }
   }
   return best_overlap >= ZONE_FALLBACK_MIN_OVERLAP ? best : -1;
}

PlanOutput BuildPlan(const PlanInput& in)
{
   PlanOutput out;
   const AreaGraph& g = *in.graph;
   out.generation = g.generation;
   out.ring_limit = EffectiveRingLimit();
   out.zone = MatchZone(g, in.active_zone, in.active_levels);

   auto name_of = [&g](FNameKey key) -> std::string {
      if (auto it = g.names.find(key); it != g.names.end())
         return it->second;
      return SeData::ToString(key);
   };

   const auto missing = CurrentMissing(g.generation);
   auto is_missing = [&missing](FNameKey level) { return missing && missing->levels.contains(level); };

   std::unordered_set<FNameKey> queued;
   auto keep_all = [&](const std::vector<FNameKey>& levels) {
      for (FNameKey level : levels)
         out.keep.insert(name_of(level));
   };
   keep_all(in.active_levels);
   keep_all(in.active_plv);
   if (out.zone < 0)
      return out;

   // The zones SE can switch to in this scenario (this chapter's variants), with their PlannerLevelSets.
   std::unordered_map<uint32_t, const std::vector<FNameKey>*> plv_of;
   for (const NeighbourInput& n : in.neighbours)
   {
      const auto it = g.zone_index.find(n.zone);
      if (it != g.zone_index.end() && int32_t(it->second) != out.zone)
         plv_of.try_emplace(it->second, &n.plv);
   }
   if (plv_of.empty())
      return out; // scenario unknown: don't guess other chapters' variants, and don't evict on it
   out.valid = true;

   if (out.ring_limit == 0)
      return out; // the RAM guard let every ring go: SE's own set only

   // Hop distances from X through the scenario's zones.
   std::vector<int32_t> hops(g.zones.size(), -1);
   hops[size_t(out.zone)] = 0;
   std::deque<uint32_t> open{uint32_t(out.zone)};
   out.rings.resize(1);
   std::vector<float> via(g.zones.size(), FLT_MAX); // nearest ring-(n-1) zone a ring-n zone is reached through
   auto distance_of = [&](uint32_t z) { return z < in.zone_distance.size() ? in.zone_distance[z] : FLT_MAX; };
   while (!open.empty())
   {
      const uint32_t x = open.front();
      open.pop_front();
      for (uint32_t y : g.adjacent[x])
      {
         if (!plv_of.contains(y))
            continue;
         if (hops[y] < 0)
         {
            hops[y] = hops[x] + 1;
            if (out.rings.size() <= size_t(hops[y]))
               out.rings.resize(size_t(hops[y]) + 1);
            out.rings[size_t(hops[y])].push_back(y);
            open.push_back(y);
         }
         if (hops[y] == hops[x] + 1)
            via[y] = std::min(via[y], x == uint32_t(out.zone) ? 0.f : distance_of(x));
      }
   }
   // Scenario zones the containment graph doesn't reach from X (e.g. across a story door) are part of the area too.
   {
      std::vector<uint32_t> rest;
      for (const auto& [z, plv] : plv_of)
      {
         if (hops[z] < 0)
            rest.push_back(z);
      }
      if (!rest.empty())
      {
         std::sort(rest.begin(), rest.end());
         out.rings.push_back(std::move(rest));
      }
   }
   // The RAM guard's cut: the outermost rings go first.
   out.whole_area = out.ring_limit >= out.rings.size() - 1; // rings[0] is X itself (empty)
   if (!out.whole_area)
      out.rings.resize(out.ring_limit + 1);
   const bool whole_area = out.whole_area;
   // Nearest first: by the zone's own distance (its Collision is often already loaded), then by the zone it is
   // reached through.
   for (auto& ring : out.rings)
   {
      std::stable_sort(ring.begin(), ring.end(), [&](uint32_t a, uint32_t b) {
         const float da = std::min(distance_of(a), via[a]);
         const float db = std::min(distance_of(b), via[b]);
         return da != db ? da < db : distance_of(a) < distance_of(b);
      });
   }
   const int32_t effective_prev = (out.zone != in.last_zone) ? in.last_zone : in.prev_zone;
   if (g_single_next_zone.load(std::memory_order_relaxed) && out.rings.size() > 1)
   {
      std::vector<uint32_t> selected;
      for (uint32_t z : out.rings[1])
      {
         if (int32_t(z) != effective_prev)
         {
            selected.push_back(z);
            if (selected.size() >= 2)
               break;
         }
      }
      if (effective_prev >= 0 &&
          std::find(out.rings[1].begin(), out.rings[1].end(), uint32_t(effective_prev)) != out.rings[1].end())
         selected.push_back(uint32_t(effective_prev));
      out.rings[1] = std::move(selected);
      out.whole_area = false;
   }

   float npc_radius = NPC_CREATE_RADIUS;
   if (g_single_next_zone.load(std::memory_order_relaxed) && out.rings.size() > 1)
   {
      float max_zone_dist = 0.f;
      for (uint32_t z : out.rings[1])
      {
         const float d = distance_of(z);
         if (d < 1e9f)
            max_zone_dist = std::max(max_zone_dist, d);
      }
      npc_radius = max_zone_dist > 0.f ? std::clamp(max_zone_dist + 4000.f, 6000.f, 20000.f) : 10000.f;
   }

   // Keep (hold when SE drops them) and preload the same zones.
   for (size_t r = 1; r < out.rings.size(); ++r)
   {
      for (uint32_t y : out.rings[r])
      {
         keep_all(g.zones[y].all);
         if (const auto* plv = plv_of[y])
         {
            for (FNameKey level : *plv)
            {
               std::string name = name_of(level);
               if (!name.starts_with("EV_"))
                  out.keep.insert(std::move(name));
            }
         }
      }
   }

   // NPCs placed in the kept zones (by the loaded Collision level under their point), nearest first; NPCs whose
   // point isn't over a loaded Collision level yet are kept by SE's own creation radius. A whole-area plan takes
   // every NPC of the scenario chain.
   std::unordered_set<FNameKey> kept_collision;
   kept_collision.insert(g.zones[size_t(out.zone)].collision.begin(), g.zones[size_t(out.zone)].collision.end());
   for (size_t r = 1; r < out.rings.size(); ++r)
   {
      for (uint32_t z : out.rings[r])
         kept_collision.insert(g.zones[z].collision.begin(), g.zones[z].collision.end());
   }
   std::vector<const NpcCandidate*> npcs;
   for (const NpcCandidate& c : in.npcs)
      npcs.push_back(&c);
   std::stable_sort(npcs.begin(), npcs.end(), [](const NpcCandidate* a, const NpcCandidate* b) { return a->distance < b->distance; });
   std::vector<PlanItem> npc_items;
   for (const NpcCandidate* c : npcs)
   {
      const bool placed_here = whole_area || (c->collision.empty()
                                                 ? c->distance < npc_radius
                                                 : std::any_of(c->collision.begin(), c->collision.end(), [&](FNameKey l) { return kept_collision.contains(l); }));
      if (!placed_here)
      {
         ++out.npcs_elsewhere;
         continue;
      }
      if (is_missing(c->group) || !queued.insert(c->group).second)
         continue;
      out.npc_bytes += c->bytes;
      ++out.npcs;
      out.keep.insert(c->short_name);
      npc_items.push_back(PlanItem{c->group, c->short_name, ItemKind::CharaSpec, 1});
   }

   // Preload queue: per ring-1 zone (nearest first) its Collision, other layouts and State levels; then the
   // NPCs; then the further rings the same way.
   const Zone& zx = g.zones[size_t(out.zone)];
   auto queue_zone = [&](uint32_t y, uint8_t ring_idx) {
      const Zone& zy = g.zones[y];
      std::vector<PlanItem> collision;
      std::vector<PlanItem> other;
      for (FNameKey level : SortedDifference(zy.all, zx.all))
      {
         std::string name = name_of(level);
         if (!IsLayoutWithPackage(name) || is_missing(level) || !queued.insert(level).second)
            continue;
         (name.ends_with("_Collision") ? collision : other).push_back(PlanItem{level, std::move(name), ItemKind::Layout, ring_idx});
      }
      std::vector<PlanItem> states;
      if (const auto* plv = plv_of[y]; plv && !plv->empty())
      {
         // PlannerLevelSets also list event levels ("EV_", cinematics: never preloaded) and the CharaSpec
         // groups SE's planner wants for that zone.
         for (FNameKey level : SortedDifference(*plv, in.active_plv))
         {
            std::string name = name_of(level);
            if (name.starts_with("EV_") || is_missing(level) || !queued.insert(level).second)
               continue;
            const ItemKind kind = name.starts_with("CharaSpec_") ? ItemKind::CharaSpec : ItemKind::State;
            states.push_back(PlanItem{level, std::move(name), kind, ring_idx});
         }
      }
      for (auto* list : {&collision, &other, &states})
      {
         for (PlanItem& item : *list)
         {
            (item.kind == ItemKind::Layout ? out.levels : out.states) += 1;
            out.queue.push_back(std::move(item));
         }
      }
   };
   for (size_t r = 1; r < out.rings.size(); ++r)
   {
      for (uint32_t y : out.rings[r])
         queue_zone(y, uint8_t(std::min<size_t>(r, 255)));
      if (r == 1)
         std::move(npc_items.begin(), npc_items.end(), std::back_inserter(out.queue));
   }
   if (out.rings.size() <= 1)
      std::move(npc_items.begin(), npc_items.end(), std::back_inserter(out.queue));
   return out;
}

// Groups without a package on disk (a load request for one never completes): checked once per area on the
// measurement worker (file sizes through the game's file system, no header reads).

// The scenario's groups the graph's names don't cover: PlannerLevelSet levels and NPC CharaSpecs.
struct ScenarioInput
{
   std::shared_ptr<const AreaGraph> graph;
   std::vector<NeighbourInput> zones; // the scenario's zones with their PlannerLevelSets
   std::vector<NpcCandidate> npcs;    // the scenario chain's NPC CharaSpecs
};

std::string FormatMB(uint64_t bytes)
{
   return std::format("{:.0f} MB", double(bytes) / double(1ull << 20));
}

void PublishMissingScenario(const ScenarioInput& in)
{
   namespace PS = PackageSizes;
   const AreaGraph& g = *in.graph;
   std::vector<FNameKey> missing_keys;
   std::unordered_set<FNameKey> seen;
   auto check = [&](FNameKey key, const std::string& name) {
      if (name.starts_with("EV_") || g.names.contains(key) || !seen.insert(key).second) // cinematics; the graph's are done
         return;
      if (!PS::OnDisk(PS::LevelPackageName(name)))
         missing_keys.push_back(key);
   };
   for (const NeighbourInput& n : in.zones)
   {
      for (FNameKey level : n.plv)
         check(level, SeData::ToString(level));
   }
   for (const NpcCandidate& c : in.npcs)
      check(c.group, c.short_name);
   const std::lock_guard lock(g_missing_mutex);
   auto merged = std::make_shared<MissingLevels>();
   merged->generation = g.generation;
   merged->scenario_done = true;
   if (g_missing && g_missing->generation == g.generation)
      merged->levels = g_missing->levels;
   merged->levels.insert(missing_keys.begin(), missing_keys.end());
   g_missing = std::move(merged);
}

// Which of the graph's groups have no package on disk (sizes only, no header reads: fast).
void PublishMissing(const AreaGraph& g)
{
   namespace PS = PackageSizes;
   auto missing = std::make_shared<MissingLevels>();
   missing->generation = g.generation;
   size_t checked = 0;
   std::string samples;
   for (const auto& [key, name] : g.names)
   {
      if (name.starts_with("EV_"))
         continue;
      ++checked;
      if (!PS::OnDisk(PS::LevelPackageName(name)))
      {
         missing->levels.insert(key);
         if (missing->levels.size() <= 6)
            samples += (samples.empty() ? "" : ", ") + name;
      }
   }
   Luma::Log::Info("[PackageSizes] {}: {} of {} groups have no package on disk and won't be preloaded (e.g. {})", g.area, missing->levels.size(), checked,
      samples.empty() ? std::string("-") : samples);
   const std::lock_guard lock(g_missing_mutex);
   g_missing = std::move(missing);
}

class Measurer
{
public:
   void Start()
   {
      std::thread([this] {
         SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
         Run();
      }).detach();
   }

   void SubmitGraph(std::shared_ptr<const AreaGraph> graph)
   {
      {
         const std::lock_guard lock(m_mutex);
         m_graph = std::move(graph);
      }
      m_cv.notify_one();
   }

   void Submit(ScenarioInput&& input)
   {
      {
         const std::lock_guard lock(m_mutex);
         m_input = std::move(input);
      }
      m_cv.notify_one();
   }

private:
   void Run()
   {
      for (;;)
      {
         std::shared_ptr<const AreaGraph> graph;
         std::optional<ScenarioInput> input;
         {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [this] { return m_graph || m_input.has_value(); });
            // The graph's groups first (the plan's layouts), then the scenario's planner levels and NPCs.
            if (m_graph)
               graph = std::exchange(m_graph, nullptr);
            else
               input = std::exchange(m_input, std::nullopt);
         }
         if (graph)
            PublishMissing(*graph);
         else if (input && input->graph)
            PublishMissingScenario(*input);
      }
   }

   std::mutex m_mutex;
   std::condition_variable m_cv;
   std::shared_ptr<const AreaGraph> m_graph;
   std::optional<ScenarioInput> m_input;
};

Measurer* g_measurer = nullptr;

class Planner
{
public:
   void Start()
   {
      std::thread([this] { Run(); }).detach();
   }

   void SubmitArea(RawArea&& area)
   {
      {
         const std::lock_guard lock(m_mutex);
         m_area = std::move(area);
         m_input.reset(); // inputs against the old graph are stale
      }
      m_cv.notify_one();
   }

   void SubmitInput(PlanInput&& input)
   {
      {
         const std::lock_guard lock(m_mutex);
         m_input = std::move(input);
      }
      m_cv.notify_one();
   }

   std::shared_ptr<const AreaGraph> TakeGraph()
   {
      const std::lock_guard lock(m_mutex);
      return std::exchange(m_graph_out, nullptr);
   }

   std::shared_ptr<const PlanOutput> TakePlan()
   {
      const std::lock_guard lock(m_mutex);
      return std::exchange(m_plan_out, nullptr);
   }

private:
   void Run()
   {
      for (;;)
      {
         std::optional<RawArea> area;
         std::optional<PlanInput> input;
         {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [this] { return m_area.has_value() || m_input.has_value(); });
            area = std::exchange(m_area, std::nullopt);
            if (!area)
               input = std::exchange(m_input, std::nullopt);
         }
         if (area)
         {
            auto graph = std::make_shared<const AreaGraph>(BuildGraph(*area));
            if (g_measurer)
               g_measurer->SubmitGraph(graph);
            const std::lock_guard lock(m_mutex);
            m_graph_out = std::move(graph);
            continue;
         }
         if (input && input->graph)
         {
            // Check each area's scenario groups once, as soon as its scenario is known.
            if (g_measurer && input->graph->generation != m_measured_generation && !input->neighbours.empty())
            {
               m_measured_generation = input->graph->generation;
               g_measurer->Submit(ScenarioInput{input->graph, input->neighbours, input->npcs});
            }
            auto plan = std::make_shared<const PlanOutput>(BuildPlan(*input));
            const std::lock_guard lock(m_mutex);
            m_plan_out = std::move(plan);
         }
      }
   }

   std::mutex m_mutex;
   std::condition_variable m_cv;
   std::optional<RawArea> m_area;
   std::optional<PlanInput> m_input;
   std::shared_ptr<const AreaGraph> m_graph_out;
   std::shared_ptr<const PlanOutput> m_plan_out;
   uint64_t m_measured_generation = 0;
};

Planner* g_planner = nullptr;

// Game thread: table snapshot and live-state sampling

RawArea SnapshotArea(const std::string& area)
{
   RawArea raw;
   raw.generation = ++g_generation;
   raw.area = area;

   for (FNameKey key : SeData::RowKeys(SeData::Table::EnvironmentSet))
   {
      const uintptr_t row = SeData::FindRow(SeData::Table::EnvironmentSet, key);
      if (!row)
         continue;
      RawZone z;
      z.key = key;
      z.levels = SeData::ReadNames(row, SeData::Field::EnvLevels);
      z.group_hidden = SeData::ReadBytes(row, SeData::Field::EnvUnvisible);
      // AdditionalEnvironmentSetId: its groups are appended after the row's own (keeping their visibility).
      if (const uintptr_t extra = SeData::FindRow(SeData::Table::EnvironmentSet, SeData::ReadName(row, SeData::Field::EnvAdditional)); extra && extra != row)
      {
         const size_t own_groups = (z.levels.size() + ZONE_GROUP_SIZE - 1) / ZONE_GROUP_SIZE;
         z.levels.resize(own_groups * ZONE_GROUP_SIZE, 0);
         z.group_hidden.resize(own_groups, 0);
         const auto extra_levels = SeData::ReadNames(extra, SeData::Field::EnvLevels);
         const auto extra_hidden = SeData::ReadBytes(extra, SeData::Field::EnvUnvisible);
         z.levels.insert(z.levels.end(), extra_levels.begin(), extra_levels.end());
         const size_t extra_groups = (extra_levels.size() + ZONE_GROUP_SIZE - 1) / ZONE_GROUP_SIZE;
         for (size_t gi = 0; gi < extra_groups; ++gi)
            z.group_hidden.push_back(gi < extra_hidden.size() ? extra_hidden[gi] : 0);
      }
      raw.zones.push_back(std::move(z));
   }
   return raw;
}

// SE's scenario: which ObjectEnvironmentSet objects (one per placement and story scenario, listed by a Location's
// EntryObjectList) are live, and which StateChange branch each one is on. SE evaluates the swap conditions
// (chapter flags) itself; we only learn the ones its current zone proves (the branch that leads to the set it
// streams) and skip any neighbour whose branch depends on a condition we don't know.
struct Scenario
{
   std::array<FNameKey, 3> set_names = {};
   FNameKey zone = 0;
   FNameKey object = 0;      // SE's current ObjectEnvironmentSet
   FNameKey location = 0;    // head of the Location chain listing it
   std::vector<FNameKey> chain; // every Location row SE activates together with it (head first)
   std::vector<FNameKey> plv; // sorted
   std::vector<NeighbourInput> neighbours;
   size_t ambiguous = 0;
   size_t flags_agree = 0;    // conditions SE's streaming proved that the story-flag evaluation gives the same way
   size_t flags_disagree = 0; // ... the other way (the evaluation is wrong for them: logged)
};

constexpr int32_t STATE_CHAIN_MAX = 32;

FNameKey StatusOf(uintptr_t sc_row)
{
   return SeData::ReadName(sc_row, SeData::Field::ScStatus);
}

// Statuses reachable from a StateChange through swaps and NextStateChange (bounded).
bool ChainReaches(FNameKey start, FNameKey status)
{
   std::vector<FNameKey> open{start};
   std::unordered_set<FNameKey> seen;
   while (!open.empty() && int32_t(seen.size()) < STATE_CHAIN_MAX)
   {
      const FNameKey cur = open.back();
      open.pop_back();
      if (!cur || !seen.insert(cur).second)
         continue;
      const uintptr_t row = SeData::FindRow(SeData::Table::StateChange, cur);
      if (!row)
         continue;
      if (StatusOf(row) == status)
         return true;
      for (FNameKey next : SeData::ReadNames(row, SeData::Field::ScSwap))
         open.push_back(next);
      for (FNameKey next : SeData::ReadNames(row, SeData::Field::ScNext))
         open.push_back(next);
   }
   return false;
}

// A StateChange's swap branches: branch i swaps to `to[i]` when condition `cond[i]` holds (or, when `negated[i]`,
// when it doesn't). SE takes the first branch that holds and stays on the row's own status when none does.
struct Swaps
{
   std::vector<FNameKey> to;
   std::vector<FNameKey> cond;
   std::vector<bool> negated;
};

Swaps ReadSwaps(uintptr_t sc_row)
{
   Swaps out;
   out.to = SeData::ReadNames(sc_row, SeData::Field::ScSwap);
   if (out.to.empty())
      return out;
   out.cond = SeData::ReadNames(sc_row, SeData::Field::ScSwapCond);
   const auto nots = SeData::ReadStrings(sc_row, SeData::Field::ScSwapCondNot);
   out.negated.resize(out.to.size());
   for (size_t i = 0; i < out.to.size(); ++i)
      out.negated[i] = i < nots.size() && nots[i] == "!";
   return out;
}

FNameKey BranchCondition(const Swaps& sw, size_t i)
{
   return i < sw.cond.size() ? sw.cond[i] : 0;
}

// Whether branch i is taken under the known conditions (nullopt when its condition is unknown).
std::optional<bool> BranchHolds(const Swaps& sw, size_t i, const std::unordered_set<FNameKey>& known_true, const std::unordered_set<FNameKey>& known_false)
{
   const FNameKey c = BranchCondition(sw, i);
   if (!c)
      return std::nullopt;
   bool value;
   if (known_true.contains(c))
      value = true;
   else if (known_false.contains(c))
      value = false;
   else if (const auto evaluated = SeData::EvaluateCondition(c))
      value = *evaluated; // story flags read from the save, as SE evaluates them when it switches zones
   else
      return std::nullopt;
   return value != sw.negated[i];
}

void RecordBranch(const Swaps& sw, size_t i, bool taken, std::unordered_set<FNameKey>& known_true, std::unordered_set<FNameKey>& known_false)
{
   const FNameKey c = BranchCondition(sw, i);
   if (!c)
      return;
   const bool value = taken != sw.negated[i];
   if (!(value ? known_false : known_true).contains(c))
      (value ? known_true : known_false).insert(c);
}

// Walks the swap branches from `start` towards `observed` (the status SE is on), recording the conditions that
// path proves true or false.
void LearnConditions(FNameKey start, FNameKey observed, std::unordered_set<FNameKey>& known_true, std::unordered_set<FNameKey>& known_false)
{
   FNameKey cur = start;
   for (int32_t step = 0; step < STATE_CHAIN_MAX && cur; ++step)
   {
      const uintptr_t row = SeData::FindRow(SeData::Table::StateChange, cur);
      if (!row)
         return;
      const Swaps sw = ReadSwaps(row);
      if (sw.to.empty())
         return;
      std::vector<bool> reaches(sw.to.size());
      size_t reaching = 0;
      size_t first = sw.to.size();
      for (size_t i = 0; i < sw.to.size(); ++i)
      {
         reaches[i] = ChainReaches(sw.to[i], observed);
         if (reaches[i])
         {
            ++reaching;
            first = std::min(first, i);
         }
      }
      const bool stays = StatusOf(row) == observed;
      if (reaching == 0)
      {
         // SE stayed here: every branch failed.
         if (stays)
         {
            for (size_t i = 0; i < sw.to.size(); ++i)
               RecordBranch(sw, i, false, known_true, known_false);
         }
         return;
      }
      if (stays)
         return; // staying and swapping both lead to what SE streams: nothing is proven
      // Branches before the first one that leads to `observed` and don't lead there themselves failed.
      for (size_t i = 0; i < first; ++i)
         RecordBranch(sw, i, false, known_true, known_false);
      if (reaching != 1)
         return; // several branches lead there: which one was taken is unknown
      RecordBranch(sw, first, true, known_true, known_false);
      cur = sw.to[first];
   }
}

// The status `start` settles on under the known conditions; 0 when it depends on an unknown one.
FNameKey ResolveChain(FNameKey start, const std::unordered_set<FNameKey>& known_true, const std::unordered_set<FNameKey>& known_false)
{
   FNameKey cur = start;
   for (int32_t step = 0; step < STATE_CHAIN_MAX && cur; ++step)
   {
      const uintptr_t row = SeData::FindRow(SeData::Table::StateChange, cur);
      if (!row)
         return 0;
      const Swaps sw = ReadSwaps(row);
      FNameKey next = 0;
      for (size_t i = 0; i < sw.to.size() && !next; ++i)
      {
         const auto holds = BranchHolds(sw, i, known_true, known_false);
         if (!holds)
            return 0;
         if (*holds)
            next = sw.to[i];
      }
      if (!next)
         return StatusOf(row);
      cur = next;
   }
   return 0;
}

std::vector<FNameKey> PlannerLevels(FNameKey plv_set)
{
   // Flatten nested PlannerLevelSet references, matching SE's 0x1410D6A20 and areaheadroom.py.
   std::vector<FNameKey> levels;
   std::vector<FNameKey> open{plv_set};
   std::unordered_set<FNameKey> seen;
   while (!open.empty())
   {
      const FNameKey cur = open.back();
      open.pop_back();
      if (!cur || !seen.insert(cur).second)
         continue;
      const uintptr_t row = SeData::FindRow(SeData::Table::PlannerLevelSet, cur);
      if (!row)
         continue;
      for (FNameKey entry : SeData::ReadNames(row, SeData::Field::PlvLevels))
      {
         if (!entry)
            continue;
         if (SeData::FindRow(SeData::Table::PlannerLevelSet, entry))
            open.push_back(entry);
         else
            levels.push_back(entry);
      }
   }
   SortUnique(levels);
   return levels;
}

constexpr size_t LOCATION_CHAIN_MAX = 64;

// The whole NextLocation chain `row` belongs to, head first (rows have at most one predecessor).
std::vector<FNameKey> LocationChain(FNameKey row)
{
   using SeData::Field;
   using SeData::Table;
   if (!SeData::HasField(Field::LocNext))
      return {row};
   std::unordered_map<FNameKey, FNameKey> prev;
   for (FNameKey loc : SeData::RowKeys(Table::Location))
   {
      const FNameKey next = SeData::ReadName(SeData::FindRow(Table::Location, loc), Field::LocNext);
      if (next && next != loc)
         prev.try_emplace(next, loc);
   }
   FNameKey head = row;
   for (size_t i = 0; i < LOCATION_CHAIN_MAX; ++i)
   {
      const auto it = prev.find(head);
      if (it == prev.end() || it->second == row)
         break;
      head = it->second;
   }
   std::vector<FNameKey> chain;
   std::unordered_set<FNameKey> seen;
   for (FNameKey cur = head; cur && chain.size() < LOCATION_CHAIN_MAX && seen.insert(cur).second;)
   {
      const uintptr_t r = SeData::FindRow(Table::Location, cur);
      if (!r)
         break;
      chain.push_back(cur);
      cur = SeData::ReadName(r, Field::LocNext);
   }
   if (chain.empty())
      chain.push_back(row);
   return chain;
}

// set_names: SE's placement, EnvironmentSetWrapper key and PlannerLevelSet (see RVA_ENV_STREAMER_LEVELSET_RET).
Scenario ResolveScenario(const std::array<FNameKey, 3>& set_names)
{
   using SeData::Field;
   using SeData::Table;
   Scenario out;
   out.set_names = set_names;
   const FNameKey placement = set_names[0];
   const FNameKey env_status = set_names[1];
   const FNameKey plv_status = set_names[2];
   out.zone = SeData::ResolveEnvironmentSet(env_status);
   if (!out.zone)
      out.zone = SeData::ResolveEnvironmentSet(placement);
   out.plv = PlannerLevels(plv_status);
   if (!SeData::HasField(Field::OesPlacement) || !SeData::HasField(Field::OesStart) || !SeData::HasField(Field::ScStatus) ||
       !SeData::HasField(Field::ScSwap) || !SeData::HasField(Field::LocEntries))
      return out;

   // SE's current ObjectEnvironmentSet: the placement's object whose chains lead to the sets SE streams.
   const auto oes_keys = SeData::RowKeys(Table::ObjectEnvironmentSet);
   int32_t best_score = 0;
   for (FNameKey key : oes_keys)
   {
      const uintptr_t row = SeData::FindRow(Table::ObjectEnvironmentSet, key);
      if (SeData::ReadName(row, Field::OesPlacement) != placement)
         continue;
      const int32_t score = (ChainReaches(SeData::ReadName(row, Field::OesStart), env_status) ? 2 : 0) +
                            (ChainReaches(SeData::ReadName(row, Field::OesPlvStart), plv_status) ? 1 : 0);
      if (score > best_score)
      {
         best_score = score;
         out.object = key;
      }
   }
   if (!out.object)
      return out;

   std::unordered_set<FNameKey> known_true;
   std::unordered_set<FNameKey> known_false;
   {
      const uintptr_t row = SeData::FindRow(Table::ObjectEnvironmentSet, out.object);
      LearnConditions(SeData::ReadName(row, Field::OesStart), env_status, known_true, known_false);
      LearnConditions(SeData::ReadName(row, Field::OesPlvStart), plv_status, known_true, known_false);
   }
   // What SE's streaming proved takes precedence; the story-flag evaluation must agree with it where both exist.
   for (const auto* known : {&known_true, &known_false})
   {
      for (FNameKey c : *known)
      {
         const auto evaluated = SeData::EvaluateCondition(c);
         if (!evaluated)
            continue;
         if (*evaluated == (known == &known_true))
         {
            ++out.flags_agree;
         }
         else
         {
            ++out.flags_disagree;
            Luma::Log::Warning("[LevelStream] Condition {} evaluates {} from story flags, but SE's streaming shows it {}", SeData::ToString(c),
               *evaluated, known == &known_true);
         }
      }
   }

   // The scenario's other placements: prefer anchoring on SE's active Location chain (gm+0x78 -> NextLocation,
   // 0x141150A60), falling back to scanning all Location rows that list out.object if needed.
   std::unordered_set<FNameKey> entries;
   bool anchored = false;
   if (const FNameKey cur_loc = SeData::CurrentLocation())
   {
      std::vector<FNameKey> cur_chain;
      std::unordered_set<FNameKey> seen;
      for (FNameKey cur = cur_loc; cur && cur_chain.size() < LOCATION_CHAIN_MAX && seen.insert(cur).second;)
      {
         const uintptr_t r = SeData::FindRow(Table::Location, cur);
         if (!r)
            break;
         cur_chain.push_back(cur);
         cur = SeData::HasField(Field::LocNext) ? SeData::ReadName(r, Field::LocNext) : 0;
      }
      for (FNameKey row : cur_chain)
      {
         const auto rows = SeData::ReadNames(SeData::FindRow(Table::Location, row), Field::LocEntries);
         if (std::find(rows.begin(), rows.end(), out.object) != rows.end())
            anchored = true;
         entries.insert(rows.begin(), rows.end());
      }
      if (anchored)
      {
         out.location = cur_loc;
         out.chain = std::move(cur_chain);
      }
      else
      {
         entries.clear();
      }
   }
   if (!anchored)
   {
      std::unordered_set<FNameKey> chain_seen;
      for (FNameKey loc : SeData::RowKeys(Table::Location))
      {
         const auto list = SeData::ReadNames(SeData::FindRow(Table::Location, loc), Field::LocEntries);
         if (std::find(list.begin(), list.end(), out.object) == list.end())
            continue;
         std::vector<FNameKey> chain = LocationChain(loc);
         if (!out.location && !chain.empty())
            out.location = chain.front();
         for (FNameKey row : chain)
         {
            if (chain_seen.insert(row).second)
               out.chain.push_back(row);
            const auto rows = SeData::ReadNames(SeData::FindRow(Table::Location, row), Field::LocEntries);
            entries.insert(rows.begin(), rows.end());
         }
      }
   }
   for (FNameKey entry : entries)
   {
      const uintptr_t row = SeData::FindRow(Table::ObjectEnvironmentSet, entry);
      if (!row || entry == out.object || SeData::ReadName(row, Field::OesPlacement) == placement)
         continue;
      const FNameKey status = ResolveChain(SeData::ReadName(row, Field::OesStart), known_true, known_false);
      const FNameKey zone = SeData::ResolveEnvironmentSet(status);
      if (!zone)
      {
         ++out.ambiguous;
         continue;
      }
      NeighbourInput n;
      n.zone = zone;
      n.object = entry;
      if (const FNameKey plv_start = SeData::ReadName(row, Field::OesPlvStart))
      {
         if (const FNameKey plv = ResolveChain(plv_start, known_true, known_false))
            n.plv = PlannerLevels(plv);
      }
      out.neighbours.push_back(std::move(n));
   }
   return out;
}

std::optional<Scenario> g_scenario; // game thread

std::pair<FNameKey, uint64_t> ResolveSpec(const std::string& spec_id)
{
   if (auto it = g_spec_cache.find(spec_id); it != g_spec_cache.end())
      return it->second;
   std::pair<FNameKey, uint64_t> result{0, NPC_UNKNOWN_BYTES};
   // SE creates the "CharaSpec_<id>" group name when it first requests the spec, so it may not exist yet.
   if (!spec_id.empty())
      result.first = SeData::FindOrAdd("CharaSpec_" + spec_id);
   if (SeData::HasField(SeData::Field::PopPackAssets) && SeData::HasField(SeData::Field::PopAssetPhysBytes))
   {
      if (const FNameKey pack_key = SeData::Find(spec_id))
      {
         if (const uintptr_t pack = SeData::FindRow(SeData::Table::CharaPopPack, pack_key))
         {
            uint64_t bytes = 0;
            for (FNameKey asset : SeData::ReadNames(pack, SeData::Field::PopPackAssets))
               bytes += uint64_t(std::max(0, SeData::ReadInt(SeData::FindRow(SeData::Table::CharaPopAsset, asset), SeData::Field::PopAssetPhysBytes)));
            if (bytes > 0)
               result.second = bytes;
         }
      }
   }
   g_spec_cache.emplace(spec_id, result);
   return result;
}

struct NpcSampleStats
{
   size_t objects = 0;
   size_t actors = 0;
   size_t specs = 0;
   size_t groups = 0;
   size_t placed = 0; // over a loaded Collision level
};
NpcSampleStats g_npc_stats;

// Loaded Collision levels of the graph's zones with their bounds (game thread, per sample).
struct CollisionBox
{
   FNameKey level = 0;
   Vec3 min;
   Vec3 max;
};

std::vector<CollisionBox> SampleCollisionBoxes(const AreaGraph& graph)
{
   NameMap<uintptr_t> loaded;
   {
      const std::lock_guard lock(g_mutex);
      loaded = g_loaded_levels;
   }
   std::vector<CollisionBox> out;
   std::unordered_set<FNameKey> seen;
   for (const Zone& zone : graph.zones)
   {
      for (FNameKey level : zone.collision)
      {
         if (!seen.insert(level).second)
            continue;
         const auto name = graph.names.find(level);
         if (name == graph.names.end())
            continue;
         const auto it = loaded.find(name->second);
         if (it == loaded.end())
            continue;
         auto cached = g_bounds_cache.find(it->second);
         if (cached == g_bounds_cache.end())
         {
            Vec3 mn, mx;
            if (!SeData::LevelBounds(it->second, mn, mx))
               continue;
            cached = g_bounds_cache.emplace(it->second, std::make_pair(mn, mx)).first;
         }
         out.push_back(CollisionBox{level, cached->second.first, cached->second.second});
      }
   }
   return out;
}

const std::optional<Vec3>& CachedObjectPosition(FNameKey object)
{
   auto [it, inserted] = g_object_pos_cache.try_emplace(object);
   if (inserted)
   {
      Vec3 pos;
      if (SeData::ObjectPosition(object, pos))
         it->second = pos;
   }
   return it->second;
}

// Every NPC SE may create in the active Location chain, with the loaded Collision levels its placement lies in
// (the planner keeps the ones placed in kept zones).
std::vector<NpcCandidate> SampleNpcs(const std::vector<FNameKey>& chain, const Vec3* player, const std::vector<CollisionBox>& boxes)
{
   std::vector<NpcCandidate> out;
   g_npc_stats = {};
   if (chain.empty() || !SeData::HasField(SeData::Field::LocEntries) || !SeData::HasField(SeData::Field::ActorCharaSpec))
      return out;

   std::unordered_map<FNameKey, size_t> by_group;
   for (FNameKey loc : chain)
   {
      const auto objects = SeData::ReadNames(SeData::FindRow(SeData::Table::Location, loc), SeData::Field::LocEntries);
      g_npc_stats.objects += objects.size();
      for (FNameKey object : objects)
      {
         const uintptr_t actor = SeData::FindRow(SeData::Table::ObjectActor, object);
         if (!actor)
            continue;
         ++g_npc_stats.actors;
         const std::string spec = SeData::ReadString(actor, SeData::Field::ActorCharaSpec);
         if (spec.empty() || spec == "None")
            continue;
         ++g_npc_stats.specs;
         const auto [group, bytes] = ResolveSpec(spec);
         if (!group)
            continue;
         ++g_npc_stats.groups;
         float distance = FLT_MAX;
         std::vector<FNameKey> collision;
         if (const auto& pos = CachedObjectPosition(object))
         {
            if (player)
            {
               const float dx = pos->x - player->x, dy = pos->y - player->y, dz = pos->z - player->z;
               distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            for (const CollisionBox& box : boxes)
            {
               if (DistanceToBox(*pos, box.min, box.max) <= NPC_ZONE_MARGIN)
                  collision.push_back(box.level);
            }
            if (!collision.empty())
               ++g_npc_stats.placed;
         }
         if (auto it = by_group.find(group); it != by_group.end())
         {
            NpcCandidate& c = out[it->second];
            c.distance = std::min(c.distance, distance);
            c.collision.insert(c.collision.end(), collision.begin(), collision.end());
            continue;
         }
         by_group.emplace(group, out.size());
         out.push_back(NpcCandidate{group, SeData::ToString(group), distance, bytes, std::move(collision)});
      }
   }
   return out;
}

std::vector<float> SampleZoneDistances(const AreaGraph& graph, const Vec3* player, const std::vector<CollisionBox>& boxes,
   const std::vector<NeighbourInput>& neighbours)
{
   std::vector<float> out(graph.zones.size(), FLT_MAX);
   if (!player)
      return out;
   std::unordered_map<FNameKey, float> box_distance;
   for (const CollisionBox& box : boxes)
      box_distance.emplace(box.level, DistanceToBox(*player, box.min, box.max));
   for (size_t i = 0; i < graph.zones.size(); ++i)
   {
      for (FNameKey level : graph.zones[i].collision)
      {
         if (const auto it = box_distance.find(level); it != box_distance.end())
            out[i] = std::min(out[i], it->second);
      }
   }
   for (const NeighbourInput& n : neighbours)
   {
      if (!n.object)
         continue;
      const auto zit = graph.zone_index.find(n.zone);
      if (zit == graph.zone_index.end() || out[zit->second] < 1e9f)
         continue;
      if (const auto& pos = CachedObjectPosition(n.object))
      {
         const float dx = pos->x - player->x;
         const float dy = pos->y - player->y;
         const float dz = pos->z - player->z;
         out[zit->second] = std::min(out[zit->second], std::sqrt(dx * dx + dy * dy + dz * dz));
      }
   }
   return out;
}

// Game thread: hold bookkeeping (callers hold g_mutex)

void UnholdLocked(uintptr_t streaming)
{
   if (auto it = g_held.find(streaming); it != g_held.end())
   {
      g_held_by_name.erase(it->second);
      g_held.erase(it);
   }
   g_evicted.erase(streaming);
}

void EvictLocked(uintptr_t streaming)
{
   if (auto it = g_held.find(streaming); it != g_held.end())
   {
      g_held_by_name.erase(it->second);
      g_held.erase(it);
      g_evicted.insert(streaming);
#if DEVELOPMENT
      ++g_stat_evictions;
#endif
   }
}

size_t FlushLocked()
{
   const size_t count = g_held.size();
   for (const auto& [streaming, name] : g_held)
      g_evicted.insert(streaming);
   g_held.clear();
   g_held_by_name.clear();
   g_held_order.clear();
   g_keep.clear();
   // Cancel our in-flight group requests: forgotten, they would finish as standing requests (in the world, hidden).
   for (const auto& [name, group] : g_in_flight_group)
      g_pending_release.push_back(group);
   g_in_flight.clear();
   g_in_flight_group.clear();
   g_failed.clear();
   return count;
}

bool SeOwnsLocked(const std::string& name)
{
   return g_active_names.contains(name) || g_se_groups.contains(name);
}

// The active party's CharaSpecs: SE drops and reloads them as zones toggle their party actors (6thTown <->
// ParkArea), re-decompressing each time. Holding the package changes nothing SE sees.
bool IsPartySpec(std::string_view name)
{
   return name.starts_with("CharaSpec_PC");
}

bool WantedLocked(const std::string& name)
{
   return g_keep.contains(name) || IsPartySpec(name);
}

// Something the plan dropped is still held (Tick releases one per frame).
bool ReleasePendingLocked()
{
   for (const auto& [streaming, name] : g_held)
   {
      if (!WantedLocked(name))
         return true;
   }
   return false;
}

// Game thread tick (from UWorld::UpdateLevelStreaming)

void Tick()
{
   // In-flight preloads a flush dropped (area change, disable): cancelled even while preloading is off.
   // A group SE has asked for since is SE's now: the group loader isn't refcounted, so our unload would cancel SE's
   // load (a level that never shows). Forget ours instead; SE's own unload ends it.
   std::vector<FNameKey> release;
   {
      const std::lock_guard lock(g_mutex);
      release.swap(g_pending_release);
      std::erase_if(release, [](FNameKey group) { return SeOwnsLocked(SeData::ToString(group)); });
   }
   for (FNameKey group : release)
      g_hook_group.fastcall<uint32_t>(PRELOAD_PRIORITY, group, uint8_t(0), uint8_t(0), uint8_t(0));

   if (!g_enabled.load(std::memory_order_relaxed) || !g_planner)
   {
      g_boost_hold_active.store(false, std::memory_order_relaxed);
      return;
   }
   const double now = NowMs();

   std::string area;
   bool area_changed = false;
   bool active_changed = false;
   double active_changed_ms = 0.0;
   std::vector<FNameKey> active;
   std::array<FNameKey, 3> set_names = {};
   {
      const std::lock_guard lock(g_mutex);
      area = g_current_area;
      set_names = g_active_set_names;
      area_changed = std::exchange(g_area_changed, false);
      active_changed = std::exchange(g_active_changed, false);
      active_changed_ms = g_active_changed_ms;
      if (active_changed || area_changed)
         active = g_active_levels;
      // A new zone gives timed-out preloads another chance: right after a zone change or fast travel SE's own
      // loads queue ahead of ours, so a timeout then doesn't mean the package is missing.
      if (active_changed)
         g_failed.clear();
   }
   if (!IsGameplayArea(area))
   {
      g_boost_hold_active.store(false, std::memory_order_relaxed);
      return;
   }

   // 1. Table snapshot on area change (and retries while optional tables are still registering).
   if (area_changed)
   {
      g_table_scans = 0;
      g_ram_low_streak = 0;
      g_last_matched_zone = -1;
      g_prev_zone = -1;
      g_boost_start_ms.store(-1.0, std::memory_order_relaxed);
      g_boost_hold_active.store(false, std::memory_order_relaxed);
#if DEVELOPMENT
      g_boost_issued = 0;
#endif
   }
   if (area_changed || (!g_tables_complete && g_table_scans < TABLE_MAX_RETRIES && now - g_last_table_scan_ms >= TABLE_RETRY_INTERVAL_MS))
   {
      g_last_table_scan_ms = now;
      ++g_table_scans;
      const bool ok = SeData::Refresh();
      using SeData::Field;
      g_tables_complete = ok && SeData::HasField(Field::WrapEnvironmentSet) && SeData::HasField(Field::PlvLevels) &&
                          SeData::HasField(Field::OesPlvStart) && SeData::HasField(Field::ScStatus) && SeData::HasField(Field::ScSwapCond) &&
                          SeData::HasField(Field::LocEntries) &&
                          SeData::HasField(Field::ActorCharaSpec) && SeData::HasField(Field::PopPackAssets);
      g_spec_cache.clear();
      g_bounds_cache.clear();
      g_object_pos_cache.clear();
      g_scenario.reset();
      Luma::Log::Info("[LevelStream] Tables for '{}' (scan {}, {:.1f} ms, {}): {}", area, g_table_scans, NowMs() - now,
         ok ? (g_tables_complete ? "complete" : "partial") : "EnvironmentSet unusable, preloading off", SeData::DescribeLayout());
      if (ok)
         g_planner->SubmitArea(SnapshotArea(area));
      g_graph.reset();
      g_plan.reset();
      {
         const std::lock_guard lock(g_mutex);
         g_queue.clear();
      }
      g_last_sample_ms = -1e9;
   }

   if (auto graph = g_planner->TakeGraph(); graph && graph->generation == g_generation)
   {
      g_graph = std::move(graph);
      g_last_sample_ms = -1e9;
#if DEVELOPMENT
      Luma::Log::Info("[LevelStream] Zone graph '{}': {} zones", g_graph->area, g_graph->zones.size());
#endif
   }
   const bool boost_loading = (g_use_bg_streaming && *g_use_bg_streaming == 0) ||
                              (g_actors_time_limit && *g_actors_time_limit >= 50.f);
   if (!g_graph)
   {
      if (boost_loading)
      {
         double start_ms = g_boost_start_ms.load(std::memory_order_relaxed);
         if (start_ms < 0.0)
         {
            start_ms = now;
            g_boost_start_ms.store(start_ms, std::memory_order_relaxed);
         }
         g_boost_hold_active.store(now - start_ms < BOOST_PRELOAD_MAX_MS, std::memory_order_relaxed);
      }
      else
      {
         g_boost_hold_active.store(false, std::memory_order_relaxed);
      }
      return;
   }

   // 2. Sample live state and ask the worker for a new plan.
   const FNameKey location = SeData::CurrentLocation();
   const bool location_changed = location != g_last_location;
   if (active_changed || location_changed || now - g_last_sample_ms >= SAMPLE_INTERVAL_MS)
   {
      g_last_sample_ms = now;
      g_last_location = location;
      if (active.empty())
      {
         const std::lock_guard lock(g_mutex);
         active = g_active_levels;
      }
      Vec3 player;
      const bool has_player = SeData::PlayerPosition(player);
      static Vec3 prev_player = {};
      static double prev_player_ms = -1e9;
      static bool has_prev_player = false;
      Vec3 zone_query = player;
      if (has_player)
      {
         const double player_now_ms = NowMs();
         if (has_prev_player)
         {
            const double dt_s = (player_now_ms - prev_player_ms) * 0.001;
            if (dt_s > 0.05 && dt_s < 5.0)
            {
               const float dx = player.x - prev_player.x;
               const float dy = player.y - prev_player.y;
               const float dz = player.z - prev_player.z;
               const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
               g_player_speed_cms = double(dist) / dt_s;
               if (g_single_next_zone.load(std::memory_order_relaxed) && dist > 20.f)
               {
                  const float lookahead = std::min((dist / float(dt_s)) * 4.0f, 4000.f);
                  const float scale = lookahead / dist;
                  zone_query.x += dx * scale;
                  zone_query.y += dy * scale;
                  zone_query.z += dz * scale;
               }
            }
            else if (dt_s >= 5.0)
            {
               g_player_speed_cms = 0.0;
            }
         }
         prev_player = player;
         prev_player_ms = player_now_ms;
         has_prev_player = true;
      }
      else
      {
         g_player_speed_cms = 0.0;
      }
      PlanInput input;
      input.graph = g_graph;
      input.active_levels = std::move(active);
      if (!g_scenario || g_scenario->set_names != set_names)
      {
         g_scenario = ResolveScenario(set_names);
#if DEVELOPMENT
         std::string candidates;
         for (const NeighbourInput& n : g_scenario->neighbours)
            candidates += (candidates.empty() ? "" : ", ") + SeData::ToString(n.zone);
         Luma::Log::Info("[LevelStream] Scenario: {} / {} / {} -> zone {} via {} (location chain {}, {} rows); candidates [{}], {} skipped (unknown condition); story-flag conditions agreeing with SE's streaming {}, disagreeing {}",
            SeData::ToString(set_names[0]), SeData::ToString(set_names[1]), SeData::ToString(set_names[2]), SeData::ToString(g_scenario->zone),
            SeData::ToString(g_scenario->object), SeData::ToString(g_scenario->location), g_scenario->chain.size(), candidates, g_scenario->ambiguous, g_scenario->flags_agree, g_scenario->flags_disagree);
#endif
      }
      input.active_zone = g_scenario->zone;
      input.active_plv = g_scenario->plv;
      input.neighbours = g_scenario->neighbours;
      input.last_zone = g_last_matched_zone;
      input.prev_zone = g_prev_zone;
      const std::vector<CollisionBox> boxes = SampleCollisionBoxes(*g_graph);
      input.zone_distance = SampleZoneDistances(*g_graph, has_player ? &zone_query : nullptr, boxes, g_scenario->neighbours);
      input.npcs = SampleNpcs(g_scenario->chain, has_player ? &player : nullptr, boxes);
      g_planner->SubmitInput(std::move(input));
   }

   // 3. Adopt the newest plan.
   if (auto plan = g_planner->TakePlan(); plan && plan->generation == g_graph->generation)
   {
#if DEVELOPMENT
      static FNameKey logged_set = 0;
      const bool zone_changed = !g_plan || g_plan->zone != plan->zone || (plan->zone < 0 && set_names[1] != logged_set);
      logged_set = set_names[1];
#endif
      g_plan = std::move(plan);
      if (g_plan->zone >= 0 && g_plan->zone != g_last_matched_zone)
      {
         g_prev_zone = g_last_matched_zone;
         g_last_matched_zone = g_plan->zone;
      }
      {
         const std::lock_guard lock(g_mutex);
         if (g_plan->valid)
            g_keep = g_plan->keep;
         else
            g_keep.insert(g_plan->keep.begin(), g_plan->keep.end()); // unknown zone/scenario: evict nothing on a guess
         g_queue.clear();
         for (const PlanItem& item : g_plan->queue)
         {
            if (!g_loaded.contains(item.short_name) && !g_in_flight.contains(item.short_name) && !g_failed.contains(item.short_name))
               g_queue.push_back(item);
         }
      }
#if DEVELOPMENT
      if (zone_changed)
      {
         Luma::Log::Info("[LevelStream] Visibility pacing since the last zone: {} AddToWorld / {} RemoveFromWorld calls put off a frame, worst frame {:.2f} ms adding / {:.2f} ms removing",
            g_stat_add_deferred, g_stat_remove_deferred, g_stat_add_frame_max_ms, g_stat_remove_frame_max_ms);
         g_stat_add_deferred = g_stat_remove_deferred = 0;
         g_stat_add_frame_max_ms = g_stat_remove_frame_max_ms = 0.0;
         const std::string zone = g_plan->zone >= 0 ? SeData::ToString(g_graph->zones[size_t(g_plan->zone)].key) : std::string("<unmatched>");
         auto list = [this_graph = g_graph.get()](const std::vector<uint32_t>& zones) {
            std::string out;
            for (uint32_t y : zones)
               out += (out.empty() ? "" : ", ") + SeData::ToString(this_graph->zones[y].key);
            return out;
         };
         std::string rings;
         for (size_t r = 1; r < g_plan->rings.size(); ++r)
            rings += std::format(" ring {} [{}]", r, list(g_plan->rings[r]));
         const std::string reach = g_plan->whole_area
            ? std::string("whole area")
            : (g_user_ring_cap.load(std::memory_order_relaxed) < g_ring_limit.load(std::memory_order_relaxed)
                  ? std::format("rings 1-{} (capped)", g_plan->ring_limit)
                  : std::format("rings 1-{} (RAM guard)", g_plan->ring_limit));
         size_t held = 0;
         size_t queued_count = 0;
         uint32_t timeouts = 0;
         {
            const std::lock_guard lock(g_mutex);
            held = g_held.size();
            queued_count = g_queue.size();
            timeouts = g_stat_timeouts;
         }
         Luma::Log::Info("[LevelStream] Zone {} (SE set {}/{}/{}){} -> {}:{}: {} layout + {} State levels, {} CharaSpecs ({} MB), {} queued, keep {}, held {}, {} NPC specs elsewhere (chain {}: {} objects, {} actors, {} specs, {} groups, {} placed); timeouts {}, private_ram={} MB",
            zone, SeData::ToString(set_names[0]), SeData::ToString(set_names[1]), SeData::ToString(set_names[2]), g_plan->valid ? "" : " [unknown scenario: keeping previous]",
            reach, rings, g_plan->levels, g_plan->states, g_plan->npcs, g_plan->npc_bytes >> 20, queued_count,
            g_plan->keep.size(), held, g_plan->npcs_elsewhere, SeData::ToString(g_scenario ? g_scenario->location : 0),
            g_npc_stats.objects, g_npc_stats.actors, g_npc_stats.specs, g_npc_stats.groups, g_npc_stats.placed, timeouts, PrivateRamMB());
      }
#endif
   }

   // 4. Issue preloads (hidden, lowest priority) once SE's own zone load had its head start, each only while the
   //    RAM available covers the area's headroom. The RAM guard: below the headroom nothing is issued and the
   //    outermost ring is let go (once the previous cut has been released, so one shortfall costs one ring). The
   //    cut stands until the area changes.
   const uint64_t headroom = HeadroomBytes(area);
   std::vector<PlanItem> to_issue;
   std::string reach_log;
   {
      const std::lock_guard lock(g_mutex);
      for (auto it = g_in_flight.begin(); it != g_in_flight.end();)
      {
         if (now - it->second >= IN_FLIGHT_TIMEOUT_MS)
         {
#if DEVELOPMENT
            ++g_stat_timeouts;
#endif
            g_failed.insert(it->first);
            // Cancel our request, or a late load would stand as a level in the world, hidden.
            if (auto group = g_in_flight_group.find(it->first); group != g_in_flight_group.end())
            {
               if (!SeOwnsLocked(it->first))
                  g_pending_release.push_back(group->second);
               g_in_flight_group.erase(group);
            }
            it = g_in_flight.erase(it);
         }
         else
         {
            ++it;
         }
      }
      double boost_start_ms = g_boost_start_ms.load(std::memory_order_relaxed);
      const bool settled = now - active_changed_ms >= SETTLE_AFTER_ZONE_CHANGE_MS;
      if (boost_loading)
      {
         if (boost_start_ms < 0.0)
         {
            boost_start_ms = now;
            g_boost_start_ms.store(boost_start_ms, std::memory_order_relaxed);
#if DEVELOPMENT
            g_boost_issued = 0;
#endif
         }
      }
      else if (boost_start_ms >= 0.0)
      {
#if DEVELOPMENT
         if (g_boost_issued > 0)
            reach_log = std::format("[LevelStream] {} boost-loading burst issued {} items in {:.0f} ms (in_flight={}, remaining={})",
               area, g_boost_issued, now - boost_start_ms, g_in_flight.size(), g_queue.size());
         g_boost_issued = 0;
#endif
         boost_start_ms = -1.0;
         g_boost_start_ms.store(-1.0, std::memory_order_relaxed);
      }

      const auto missing = CurrentMissing(g_generation);
      const bool missing_ready = missing && missing->scenario_done;
      const bool boost_window = boost_loading && boost_start_ms >= 0.0 && (now - boost_start_ms < BOOST_PRELOAD_MAX_MS);
      const bool boost_burst = boost_window && missing_ready;
      const bool moving = g_player_speed_cms >= PLAYER_MOVING_SPEED_CMS;
      const double issue_interval = moving ? ISSUE_INTERVAL_MOVING_MS : ISSUE_INTERVAL_IDLE_MS;
      const size_t max_in_flight = boost_burst ? MAX_IN_FLIGHT_BOOST : (moving ? MAX_IN_FLIGHT_MOVING : MAX_IN_FLIGHT_IDLE);

      if (boost_window && (!missing_ready || !g_plan || !g_plan->valid))
         g_boost_hold_active.store(true, std::memory_order_relaxed);

      if (boost_burst || (settled && !boost_loading && now - g_last_check_ms >= issue_interval))
      {
         if (!boost_burst)
            g_last_check_ms = now;
         const uint64_t available = AvailablePhysicalRam();
         const size_t limit = EffectiveRingLimit();
         const bool plan_current = g_plan && g_plan->valid && g_plan->ring_limit == limit;
         if (available >= headroom)
            g_ram_low_streak = 0;
         if (!boost_burst && plan_current && !ReleasePendingLocked())
         {
            const size_t outermost = g_plan->rings.empty() ? 0 : g_plan->rings.size() - 1;
            if (available < headroom && outermost > 0)
            {
               if (++g_ram_low_streak >= RAM_GUARD_STREAK)
               {
                  g_ram_low_streak = 0;
                  g_ring_limit.store(outermost - 1, std::memory_order_relaxed);
                  g_last_sample_ms = -1e9; // replan now
                  reach_log = std::format("[LevelStream] {} RAM guard: {} available, under the {} headroom; letting ring {} go (keeping rings 1-{})",
                     area, FormatMB(available), FormatMB(headroom), outermost, outermost - 1);
               }
            }
#if DEVELOPMENT
            else if (g_queue.empty() && g_in_flight.empty() && outermost > 0 && g_reach_logged != area)
            {
               g_reach_logged = area;
               reach_log = std::format("[LevelStream] {} preloads loaded ({}): {} available, {} headroom, private_ram={} MB, {} packages loaded, {} held hidden", area,
                  g_plan->whole_area ? std::string("whole area") : std::format("rings 1-{}", outermost), FormatMB(available), FormatMB(headroom), PrivateRamMB(),
                  g_loaded.size(), g_held.size());
            }
#endif
         }
         while (available >= headroom && !g_queue.empty() && g_in_flight.size() + to_issue.size() < max_in_flight)
         {
            PlanItem item = std::move(g_queue.front());
            g_queue.pop_front();
            if ((missing && missing->levels.contains(item.group)) ||
                g_loaded.contains(item.short_name) || g_in_flight.contains(item.short_name) || g_failed.contains(item.short_name))
               continue;
            // SE owns it (its zone set or its own group request): any command from us would race SE's and can
            // hide a level SE is showing at a zone boundary.
            if (SeOwnsLocked(item.short_name))
               continue;
            g_in_flight[item.short_name] = now;
            g_in_flight_group[item.short_name] = item.group;
            to_issue.push_back(std::move(item));
         }
         if (boost_burst && g_plan && g_plan->valid)
         {
            const bool more_work = !g_in_flight.empty() || (!g_queue.empty() && available >= headroom);
            g_boost_hold_active.store(more_work, std::memory_order_relaxed);
         }
         else if (!boost_window)
         {
            g_boost_hold_active.store(false, std::memory_order_relaxed);
         }
#if DEVELOPMENT
         if (boost_burst && !to_issue.empty())
            g_boost_issued += to_issue.size();
#endif
      }
      else if (!boost_window)
      {
         g_boost_hold_active.store(false, std::memory_order_relaxed);
      }
   }
   for (const PlanItem& item : to_issue)
   {
      // Load hidden (unvisible=1): with 0 SE shows the level as soon as it loads, which pops the neighbour's
      // geometry and its hidden chapter/time-of-day groups into view. SE's own request for the set shows it.
      // Our request is dropped as soon as the level has loaded (Hook_SetLoadedLevel) and the level is held out of the world.
      g_hook_group.fastcall<uint32_t>(PRELOAD_PRIORITY, item.group, uint8_t(1), uint8_t(1), uint8_t(0));
#if DEVELOPMENT
      ++g_stat_issued;
#endif
   }
   if (!reach_log.empty())
      Luma::Log::Info("{}", reach_log);

   // 5. Let go of held levels the plan no longer wants, one per frame (like UE's one level at a time): each unload
   //    frees GPU memory, and a batch of them lands as one release burst on the RHI thread. Within an area nothing
   //    leaves unless the RAM guard cuts a ring; area changes release everything (FlushLocked).
   {
      const std::lock_guard lock(g_mutex);
      uintptr_t victim = 0;
      if (g_held_order.size() > g_held.size() * 2 + 64)
         std::erase_if(g_held_order, [](uintptr_t s) { return !g_held.contains(s); });
      while (!g_held_order.empty() && !g_held.contains(g_held_order.front()))
         g_held_order.pop_front();
      for (const uintptr_t streaming : g_held_order)
      {
         auto it = g_held.find(streaming);
         if (it != g_held.end() && !WantedLocked(it->second))
         {
            victim = streaming;
            break;
         }
      }
      if (victim)
         EvictLocked(victim);
   }
}

// Hooks

uint32_t __fastcall Hook_StreamLevelSet(uint8_t slot, int32_t priority, const void* tarray_fnames, const void* a4)
{
#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   const uint32_t result = g_hook_levelset.fastcall<uint32_t>(slot, priority, tarray_fnames, a4);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif

   std::vector<FNameKey> levels;
   if (tarray_fnames)
   {
      const uintptr_t arr = reinterpret_cast<uintptr_t>(tarray_fnames);
      const uintptr_t data = ReadPtrSafe(arr);
      const int32_t count = std::clamp(int32_t(ReadU64Safe(arr + 8) & 0xFFFFFFFFull), 0, 1024);
      levels.reserve(size_t(count));
      for (int32_t i = 0; i < count; ++i)
         levels.push_back(ReadU64Safe(data + uintptr_t(i) * 8));
   }

   if (slot == LEVELSET_SLOT_ENVIRONMENT && !levels.empty())
   {
      std::array<FNameKey, 3> set_names = {};
      if (tarray_fnames && reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base == RVA_ENV_STREAMER_LEVELSET_RET)
      {
         for (size_t i = 0; i < set_names.size(); ++i)
            set_names[i] = ReadU64Safe(reinterpret_cast<uintptr_t>(tarray_fnames) + OFF_ENV_LIST_NAMES_FROM_ARRAY + i * 8);
      }
      std::string area;
      for (FNameKey level : levels)
      {
         const std::string name = SeData::ToString(level);
         const std::string_view a = AreaOfGroup(name);
         if (!a.empty() && a != "000-COMON")
         {
            area = std::string(a);
            break;
         }
      }
      SortUnique(levels);
      NameSet active_names;
      for (FNameKey level : levels)
         active_names.insert(SeData::ToString(level));
      if (!area.empty())
      {
         const double now = NowMs();
#if DEVELOPMENT
         std::string prev_area;
         size_t flushed = 0;
         bool changed_area = false;
#endif
         {
            const std::lock_guard lock(g_mutex);
            if (g_current_area != area)
            {
#if DEVELOPMENT
               prev_area = g_current_area;
               changed_area = true;
               flushed =
#endif
                  FlushLocked();
               g_se_groups.clear();
               g_ring_limit.store(SIZE_MAX, std::memory_order_relaxed); // a new area starts with its whole scenario
               g_current_area = area;
               g_area_changed = true;
            }
            g_active_levels = levels;
            g_active_set_names = set_names;
            g_active_names = std::move(active_names);
            g_active_changed = true;
            g_active_changed_ms = now;
         }
#if DEVELOPMENT
         if (changed_area)
            Luma::Log::Info("[LevelStream] Area '{}' -> '{}' (released {} held levels)", prev_area.empty() ? "<init>" : prev_area, area, flushed);
#endif
      }
   }

#if DEVELOPMENT
   std::string preview;
   for (size_t i = 0; i < std::min<size_t>(levels.size(), 4); ++i)
      preview += (i ? ", " : "") + SeData::ToString(levels[i]);
   Luma::Profile::HitchRecorder::RecordEvent("level-set-load", _ReturnAddress(), t0, t1,
      std::format("slot={} prio={} count={} [{}]", int(slot), priority, levels.size(), preview));
#endif
   return result;
}

// Whether this AddToWorld/RemoveFromWorld runs under the shared frame budget: a game world whose match started
// (time limits are ignored before that), not boost-loading (SE saves/restores time limits around loading screens),
// and not flushing streaming, which loops until nothing is pending and needs every level started in the call.
bool PacesVisibility(uintptr_t world)
{
   if (!g_actors_time_limit || !g_pace_visibility.load(std::memory_order_relaxed))
      return false;
   if (g_use_bg_streaming && *g_use_bg_streaming == 0)
      return false;
   if (*g_actors_time_limit >= 50.f)
      return false;
   const uint32_t world_type = *reinterpret_cast<const uint32_t*>(world + OFF_WORLD_TYPE);
   if (((world_type - 1u) & ~4u) != 0)
      return false;
   if ((*reinterpret_cast<const uint32_t*>(world + OFF_WORLD_FLAGS) & 0x40u) == 0)
      return false;
   return *reinterpret_cast<const uint32_t*>(world + OFF_WORLD_FLUSH_TYPE) == 0;
}

void __fastcall Hook_UpdateLevelStreaming(uintptr_t world)
{
#if DEVELOPMENT
   g_stat_add_frame_max_ms = std::max(g_stat_add_frame_max_ms, g_add_cumul_ms);
   g_stat_remove_frame_max_ms = std::max(g_stat_remove_frame_max_ms, g_remove_cumul_ms);
#endif
   g_add_cumul_ms = 0.0;
   g_remove_cumul_ms = 0.0;
   g_hook_update_streaming.fastcall<void>(world);
   Tick();
}

int64_t __fastcall Hook_SetLoadedLevel(uintptr_t streaming, uintptr_t new_level)
{
   const uintptr_t old_level = ReadPtrSafe(streaming + OFF_STREAMING_LOADED_LEVEL);
   const uintptr_t caller_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base;
   const bool from_update_streaming = caller_rva >= RVA_UPDATE_STREAMING_INNER && caller_rva < RVA_UPDATE_STREAMING_INNER_END;

   // UWorld::UpdateLevelStreamingInner unloading a (hidden) level: keep it if the plan still wants it.
   if (new_level == 0 && old_level != 0 && from_update_streaming)
   {
      bool hold = false;
      bool evicted = false;
      {
         const std::lock_guard lock(g_mutex);
         if (g_evicted.erase(streaming) > 0)
         {
            // Restore bIsRequestingUnloadAndRemoval so UWorld::UpdateLevelStreaming removes it cleanly.
            *reinterpret_cast<uint32_t*>(streaming + OFF_STREAMING_REMOVE_FLAGS) |= 2u;
            evicted = true;
         }
         else if (g_held.contains(streaming))
         {
            return 0; // still held; UE retries every tick
         }
      }
      if (!evicted && g_enabled.load(std::memory_order_relaxed))
      {
         const std::string name(ShortName(StreamingPackageName(streaming, old_level)));
         const std::lock_guard lock(g_mutex);
         // Nothing requests it any more (SE's set dropped it, which also cancels a request of ours).
         if (!name.empty() && IsGameplayArea(g_current_area) && WantedLocked(name))
         {
            g_held[streaming] = name;
            g_held_by_name[name] = streaming;
            g_held_order.push_back(streaming);
#if DEVELOPMENT
            ++g_stat_holds;
#endif
            hold = true;
         }
      }
      if (hold)
         return 0;
   }
   else if (new_level != 0)
   {
      const std::lock_guard lock(g_mutex);
      UnholdLocked(streaming);
   }
   else
   {
      const std::lock_guard lock(g_mutex);
      UnholdLocked(streaming);
   }

   const bool is_load = new_level != 0 && old_level == 0;
   const bool is_unload = new_level == 0 && old_level != 0;
   std::string name;
   if (is_load || is_unload)
      name = std::string(ShortName(StreamingPackageName(streaming, new_level ? new_level : old_level)));

#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   const int64_t result = g_hook_set_loaded.fastcall<int64_t>(streaming, new_level);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif

   FNameKey release_group = 0;
   if (!name.empty())
   {
      const std::lock_guard lock(g_mutex);
      if (is_load)
      {
         g_loaded.insert(name);
         g_loaded_levels[name] = new_level;
         if (auto it = g_in_flight_group.find(name); it != g_in_flight_group.end())
         {
            // Our preload finished: drop our load request; the unload that follows is held while wanted. If SE
            // has asked for it meanwhile our unload command would cancel SE's (visible flicker), so leave it.
            if (!SeOwnsLocked(name))
               release_group = it->second;
            g_in_flight_group.erase(it);
            g_in_flight.erase(name);
#if DEVELOPMENT
            ++g_stat_ready;
#endif
         }
      }
      else
      {
         g_loaded.erase(name);
         g_loaded_levels.erase(name);
      }
   }
   if (release_group)
      g_hook_group.fastcall<uint32_t>(PRELOAD_PRIORITY, release_group, uint8_t(0), uint8_t(0), uint8_t(0));

#if DEVELOPMENT
   if (!name.empty())
   {
      ThrashCounts counts;
      {
         const std::lock_guard lock(g_mutex);
         auto& entry = g_pkg_counts[name];
         (is_load ? entry.loads : entry.unloads) += 1;
         counts = entry;
      }
      Luma::Profile::HitchRecorder::RecordEvent(is_load ? "level-loaded" : "level-unloaded", _ReturnAddress(), t0, t1,
         std::format("{} (L{} U{})", name, counts.loads, counts.unloads));
   }
#endif
   return result;
}

void __fastcall Hook_AddToWorld(uintptr_t world, uintptr_t level, uintptr_t transform)
{
   const bool was_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;

   // Shared frame budget: once this frame's AddToWorld time reaches the game's limit, neither start a new level nor
   // continue the pending one; otherwise give it what's left. The zone the player is in stays exempt so it keeps
   // per-level time slicing and only counts against the budget. Because only one level becomes visible at a time, a
   // paced neighbour level holding the slot while a current-zone level waits is exempt too until it finishes.
   const bool counted = PacesVisibility(world) && *g_actors_time_limit > 0.f;
   bool paced = counted;
   if (counted)
   {
      const uintptr_t pending = *reinterpret_cast<const uintptr_t*>(world + OFF_WORLD_PENDING_VISIBILITY);
      bool current_zone = false;
      {
         const std::string level_name(ShortName(LevelPackageName(level)));
         const std::lock_guard lock(g_mutex);
         current_zone = g_active_names.contains(level_name);
      }
      if (current_zone)
      {
         paced = false;
         // Another level is mid-way through AddToWorld: this one can't start until it finishes.
         g_current_zone_waiting = pending != 0 && pending != level;
      }
      else if (pending == level && g_current_zone_waiting)
      {
         paced = false;
      }
   }
   const float limit_ms = counted ? *g_actors_time_limit : 0.f;
   float written_limit = 0.f;
   if (paced)
   {
      const double remaining_ms = double(limit_ms) - g_add_cumul_ms;
      if (remaining_ms <= 0.0)
      {
#if DEVELOPMENT
         ++g_stat_add_deferred;
#endif
         return;
      }
      written_limit = float(remaining_ms);
      *g_actors_time_limit = written_limit;
   }
   const double start_ms = NowMs();
#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   g_hook_add_to_world.fastcall<void>(world, level, transform);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   if (paced && *g_actors_time_limit == written_limit)
      *g_actors_time_limit = limit_ms;
   if (counted)
      g_add_cumul_ms += NowMs() - start_ms;
   if (*reinterpret_cast<const uintptr_t*>(world + OFF_WORLD_PENDING_VISIBILITY) == 0)
      g_current_zone_waiting = false; // the slot is free again
   const bool now_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;

#if DEVELOPMENT
   bool cache_hit = false;
#endif
   std::string name;
   if (!was_visible && now_visible)
   {
      name = std::string(ShortName(LevelPackageName(level)));
      const std::lock_guard lock(g_mutex);
      if (auto it = g_held_by_name.find(name); it != g_held_by_name.end())
      {
         UnholdLocked(it->second);
#if DEVELOPMENT
         cache_hit = true;
         ++g_stat_hits;
#endif
      }
   }
#if DEVELOPMENT
   if ((!was_visible && now_visible) || TicksToMs(t1 - t0) >= 2.0)
   {
      if (name.empty())
         name = std::string(ShortName(LevelPackageName(level)));
      Luma::Profile::HitchRecorder::RecordEvent("level-add-to-world", _ReturnAddress(), t0, t1,
         std::format("{} done={}{}", name, now_visible ? 1 : 0, cache_hit ? " [CACHE HIT]" : ""));
   }
#endif
}

uint32_t __fastcall Hook_StreamLevelGroup(int32_t priority, uint64_t group, uint8_t b_load, uint8_t b_unvisible, uint8_t b_flags)
{
#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   const uint32_t result = g_hook_group.fastcall<uint32_t>(priority, group, b_load, b_unvisible, b_flags);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif

   // SE asks for a level we are holding: it owns it again (it may stay hidden, e.g. CharaSpec/State loads).
   bool any_held = false;
   {
      const std::lock_guard lock(g_mutex);
      any_held = !g_held.empty();
   }
   const std::string name = SeData::ToString(group);
   if (!name.empty())
   {
      const std::lock_guard lock(g_mutex);
      if (b_load)
         ++g_se_groups[name];
      else if (auto it = g_se_groups.find(name); it != g_se_groups.end() && --it->second <= 0)
         g_se_groups.erase(it);
   }
   if (b_load && any_held && !name.empty())
   {
      const std::lock_guard lock(g_mutex);
      if (auto it = g_held_by_name.find(name); it != g_held_by_name.end())
      {
         UnholdLocked(it->second);
#if DEVELOPMENT
         ++g_stat_hits;
#endif
      }
   }

#if DEVELOPMENT
   ThrashCounts counts;
   {
      const std::lock_guard lock(g_mutex);
      auto& entry = g_group_counts[name];
      (b_load ? entry.loads : entry.unloads) += 1;
      counts = entry;
   }
   Luma::Profile::HitchRecorder::RecordEvent(b_load ? "level-group-load" : "level-group-unload", _ReturnAddress(), t0, t1,
      std::format("{} prio={} unvis={} flags={} (L{} U{})", name, priority, int(b_unvisible), int(b_flags), counts.loads, counts.unloads));
#endif
   return result;
}

void __fastcall Hook_RemoveFromWorld(uintptr_t world, uintptr_t level, uint8_t allow_incremental)
{
   const bool was_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;

   // Shared frame budget, as in Hook_AddToWorld, against the unregister time limit. Only incremental removals: the
   // others (world teardown) must finish in the call. A limit of 0 removes in one go, so leave it alone.
   const bool paced = allow_incremental != 0 && was_visible && PacesVisibility(world) && *g_unregister_time_limit > 0.f;
   const float limit_ms = paced ? *g_unregister_time_limit : 0.f;
   float written_limit = 0.f;
   if (paced)
   {
      const double remaining_ms = double(limit_ms) - g_remove_cumul_ms;
      if (remaining_ms <= 0.0)
      {
#if DEVELOPMENT
         ++g_stat_remove_deferred;
#endif
         return;
      }
      written_limit = float(remaining_ms);
      *g_unregister_time_limit = written_limit;
   }
   const double start_ms = NowMs();
#if DEVELOPMENT
   const int64_t t0 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   g_hook_remove_from_world.fastcall<void>(world, level, allow_incremental);
#if DEVELOPMENT
   const int64_t t1 = Luma::Profile::HitchRecorder::GetTicks();
#endif
   if (paced)
   {
      if (*g_unregister_time_limit == written_limit)
         *g_unregister_time_limit = limit_ms;
      g_remove_cumul_ms += NowMs() - start_ms;
   }
#if DEVELOPMENT
   const bool now_visible = (ReadU8Safe(level + OFF_ULEVEL_FLAGS) & 8u) != 0;
   if ((was_visible && !now_visible) || TicksToMs(t1 - t0) >= 2.0)
   {
      Luma::Profile::HitchRecorder::RecordEvent("level-remove-from-world", _ReturnAddress(), t0, t1,
         std::format("{} done={}", ShortName(LevelPackageName(level)), !now_visible ? 1 : 0));
   }
#endif
}

// EndLevelLoader::Tick at +0x16DB730: rdx = ULevelStreaming*, ecx = flags & 0x20 (bShouldBeLoaded), al = flags.
// SE waits for unloads to finish before loading further sets; a held level counts as finished (set bit 2).
void MidHook_EndLevelLoaderUnloadWait(SafetyHookContext& ctx)
{
   if (ctx.rcx != 0)
      return;
   const std::lock_guard lock(g_mutex);
   if (g_held.contains(ctx.rdx))
      ctx.rax |= 4u;
}

// EndLevelLoader::Tick right after `or dword ptr [rax+0B8h], 2` (bIsRequestingUnloadAndRemoval): clear it
// again for held levels so UWorld::UpdateLevelStreamingInner can show them when SE asks for them.
void MidHook_ClearUnloadAndRemoval(SafetyHookContext& ctx)
{
   if (ctx.rax < 0x10000)
      return;
   const std::lock_guard lock(g_mutex);
   if (g_held.contains(ctx.rax))
      *reinterpret_cast<uint32_t*>(ctx.rax + OFF_STREAMING_REMOVE_FLAGS) &= ~2u;
}

// Loading-screen readiness gate at +0x0FF3AD1 (right before SetBoostLoading(false)): while boost_burst still
// has Ring/area preloads in flight or queued (capped at BOOST_PRELOAD_MAX_MS), jump to +0x0FF5999 to retry next frame.
void MidHook_LoadingScreenWait(SafetyHookContext& ctx)
{
   if (!g_enabled.load(std::memory_order_relaxed) || !g_boost_hold_active.load(std::memory_order_relaxed))
      return;
   if (!g_use_bg_streaming || *g_use_bg_streaming != 0)
      return;
   const double start_ms = g_boost_start_ms.load(std::memory_order_relaxed);
   if (start_ms < 0.0 || NowMs() - start_ms >= BOOST_PRELOAD_MAX_MS)
   {
      g_boost_hold_active.store(false, std::memory_order_relaxed);
      return;
   }
   ctx.rip = g_base + RVA_LOADING_SCREEN_WAIT;
}

bool IsExpectedExe(HMODULE mod, uintptr_t& image_size)
{
   wchar_t path[MAX_PATH] = {};
   if (GetModuleFileNameW(mod, path, MAX_PATH) == 0)
      return false;
   const std::wstring_view sv(path);
   const size_t slash = sv.find_last_of(L"\\/");
   const std::wstring filename(slash != std::wstring_view::npos ? sv.substr(slash + 1) : sv);
   if (_wcsicmp(filename.c_str(), L"ff7remake_.exe") != 0)
      return false;
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE)
      return false;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const uint8_t*>(mod) + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE)
      return false;
   image_size = nt->OptionalHeader.SizeOfImage;
   return image_size > RVA_UPDATE_STREAMING_INNER_END;
}
} // namespace

void SetEnabled(bool enabled)
{
   const bool prev = g_enabled.exchange(enabled, std::memory_order_relaxed);
   if (prev == enabled)
      return;
   const std::lock_guard lock(g_mutex);
   if (!enabled)
   {
      const size_t released = FlushLocked();
      g_queue.clear();
      Luma::Log::Info("[LevelStream] Neighbour preloading disabled (released {} held levels)", released);
   }
   else
   {
      g_area_changed = true; // re-snapshot and re-plan
      g_active_changed = true;
      Luma::Log::Info("[LevelStream] Neighbour preloading enabled");
   }
}

void SetMaxRings(int32_t max_rings)
{
   const bool single_next = max_rings == 3;
   const size_t cap = single_next ? 1 : (max_rings <= 0 ? SIZE_MAX : size_t(max_rings));
   const size_t prev_cap = g_user_ring_cap.exchange(cap, std::memory_order_relaxed);
   const bool prev_single = g_single_next_zone.exchange(single_next, std::memory_order_relaxed);
   if (prev_cap == cap && prev_single == single_next)
      return;
   {
      const std::lock_guard lock(g_mutex);
      g_active_changed = true;
   }
   Luma::Log::Info("[LevelStream] Preload reach set to {}",
      single_next ? std::string("next zone (directional)") : (cap == SIZE_MAX ? std::string("whole area") : std::format("rings 1-{}", cap)));
}


void SetPaceVisibility(bool enabled)
{
   if (g_pace_visibility.exchange(enabled, std::memory_order_relaxed) != enabled)
      Luma::Log::Info("[LevelStream] Level visibility pacing {}", enabled ? "on (one shared time budget per frame)" : "off (each level's own time limit)");
}

void Install()
{
   HMODULE exe = GetModuleHandleW(nullptr);
   uintptr_t image_size = 0;
   if (!exe || !IsExpectedExe(exe, image_size))
   {
      Luma::Log::Warning("[LevelStream] Skipping: unexpected executable or image size");
      return;
   }
   g_base = reinterpret_cast<uintptr_t>(exe);
   if (!SeData::Init(g_base, image_size))
   {
      Luma::Log::Warning("[LevelStream] Skipping: SE table registry outside the image");
      return;
   }

   auto try_hook = [](safetyhook::InlineHook& slot, uintptr_t rva, void* detour, const char* label) {
      if (auto res = safetyhook::InlineHook::create(reinterpret_cast<void*>(g_base + rva), detour))
         slot = std::move(*res);
      else
         Luma::Log::Warning("[LevelStream] Failed to hook {} (+0x{:X})", label, rva);
   };
   try_hook(g_hook_group, RVA_END_STREAM_GROUP, reinterpret_cast<void*>(&Hook_StreamLevelGroup), "EndLevelLoader::StreamLevelGroup");
   try_hook(g_hook_levelset, RVA_END_STREAM_LEVELSET, reinterpret_cast<void*>(&Hook_StreamLevelSet), "EndLevelLoader::StreamLevelSet");
   try_hook(g_hook_set_loaded, RVA_SET_LOADED_LEVEL, reinterpret_cast<void*>(&Hook_SetLoadedLevel), "ULevelStreaming::SetLoadedLevel");
   try_hook(g_hook_update_streaming, RVA_UPDATE_STREAMING, reinterpret_cast<void*>(&Hook_UpdateLevelStreaming), "UWorld::UpdateLevelStreaming");
   // The time limit globals must hold the game's cvar values (ms) before AddToWorld may rewrite them.
   {
      float* actors = reinterpret_cast<float*>(g_base + RVA_ACTORS_UPDATE_TIME_LIMIT);
      float* unregister = reinterpret_cast<float*>(g_base + RVA_UNREGISTER_TIME_LIMIT);
      auto plausible = [](float ms) { return std::isfinite(ms) && ms >= 0.f && ms <= 1000.f; };
      if (plausible(*actors) && *actors > 0.f && plausible(*unregister))
      {
         g_actors_time_limit = actors;
         g_unregister_time_limit = unregister;
         Luma::Log::Info("[LevelStream] Level visibility paced per frame: {} ms of AddToWorld, {} ms of RemoveFromWorld", *actors, *unregister);
      }
      else
      {
         Luma::Log::Warning("[LevelStream] Level streaming time limits look wrong ({} / {}); visibility pacing off", *actors, *unregister);
      }
      int32_t* use_bg = reinterpret_cast<int32_t*>(g_base + RVA_USE_BG_LEVEL_STREAMING);
      if (*use_bg == 0 || *use_bg == 1)
         g_use_bg_streaming = use_bg;
   }
   try_hook(g_hook_add_to_world, RVA_ADD_TO_WORLD, reinterpret_cast<void*>(&Hook_AddToWorld), "UWorld::AddToWorld");
   try_hook(g_hook_remove_from_world, RVA_REMOVE_FROM_WORLD, reinterpret_cast<void*>(&Hook_RemoveFromWorld), "UWorld::RemoveFromWorld");
   if (auto mid = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + RVA_END_LOADER_UNLOAD_WAIT), &MidHook_EndLevelLoaderUnloadWait))
      g_mid_unload_wait = std::move(*mid);
   else
      Luma::Log::Warning("[LevelStream] Failed to install MidHook at +0x{:X}", RVA_END_LOADER_UNLOAD_WAIT);
   if (auto mid = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + RVA_END_LOADER_POST_REMOVE), &MidHook_ClearUnloadAndRemoval))
      g_mid_post_remove = std::move(*mid);
   else
      Luma::Log::Warning("[LevelStream] Failed to install MidHook at +0x{:X}", RVA_END_LOADER_POST_REMOVE);
   {
      const uint8_t* jne_ptr = reinterpret_cast<const uint8_t*>(g_base + RVA_LOADING_SCREEN_READY - 6);
      const uint8_t* ready_ptr = reinterpret_cast<const uint8_t*>(g_base + RVA_LOADING_SCREEN_READY);
      constexpr uint8_t EXPECTED_JNE[6] = {0x0F, 0x85, 0xC8, 0x1E, 0x00, 0x00};
      constexpr uint8_t EXPECTED_READY[12] = {0x49, 0xC7, 0x84, 0x24, 0xA0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0xBF};
      if (std::memcmp(jne_ptr, EXPECTED_JNE, sizeof(EXPECTED_JNE)) == 0 &&
          std::memcmp(ready_ptr, EXPECTED_READY, sizeof(EXPECTED_READY)) == 0)
      {
         if (auto mid = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + RVA_LOADING_SCREEN_READY), &MidHook_LoadingScreenWait))
         {
            g_mid_loading_wait = std::move(*mid);
            Luma::Log::Info("[LevelStream] Installed loading-screen hold MidHook at +0x{:X}", RVA_LOADING_SCREEN_READY);
         }
         else
         {
            Luma::Log::Warning("[LevelStream] Failed to install loading-screen hold MidHook at +0x{:X}", RVA_LOADING_SCREEN_READY);
         }
      }
      else
      {
         Luma::Log::Warning("[LevelStream] Loading-screen hold bytes mismatch at +0x{:X}; skipping MidHook", RVA_LOADING_SCREEN_READY);
      }
   }

   // Intentionally leaked: the detached worker may still be waiting on it at process exit.
   PackageSizes::Init(g_base);
   g_measurer = new Measurer();
   g_measurer->Start();
   g_planner = new Planner();
   g_planner->Start();

   Luma::Log::Info("[LevelStream] Ready (enabled={}; preloads the whole area, nearest ring first, while RAM covers the area's headroom)", g_enabled.load());
}
} // namespace FF7R::LevelStreaming
