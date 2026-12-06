#include "Profile/HitchRecorder.hpp"

#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Profile/StackWalk.hpp"
#include "Profile/ThreadNames.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Utils/Json.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Profile {
namespace HitchRecorder {
namespace {
int64_t GetFrequency()
{
   static const int64_t frequency = [] {
      LARGE_INTEGER value;
      QueryPerformanceFrequency(&value);
      return value.QuadPart;
   }();
   return frequency;
}

double ToMs(int64_t ticks)
{
   return double(ticks) * 1000.0 / double(GetFrequency());
}

int64_t FromMs(double ms)
{
   return int64_t(ms * double(GetFrequency()) / 1000.0);
}
} // namespace

int64_t GetTicks()
{
   LARGE_INTEGER value;
   QueryPerformanceCounter(&value);
   return value.QuadPart;
}

#if DEVELOPMENT
namespace {
constexpr size_t FRAME_HISTORY = 120;
constexpr uint64_t WARMUP_FRAMES = 60;
constexpr double HISTORY_SECONDS = 4.0;
constexpr size_t MAX_REPORTS = 100;
constexpr size_t MAX_EVENTS = 16384;
constexpr double EVENT_LOOKBACK_MS = 2000.0;
constexpr double THREAD_REFRESH_SECONDS = 0.5;
constexpr double MODULE_REFRESH_SECONDS = 2.0;
constexpr size_t MAX_SELF = 25;
constexpr size_t MAX_INCLUSIVE = 40;
constexpr size_t MAX_WAITS = 15;
constexpr size_t MAX_STACKS = 12;
constexpr size_t MAX_CULPRITS = 20;
constexpr size_t MAX_EVENT_REPORTS = 300;
constexpr size_t MAX_EVENT_REPORTS_PER_KIND = 60;
constexpr size_t MAX_REQUEST_DETAILS = 50000;
constexpr size_t MAX_REPEATED_REQUESTS = 40;
constexpr size_t MAX_MODULES = 12;
constexpr size_t SUMMARY_OTHER_THREADS = 3;

struct Sample
{
   int64_t ticks = 0;
   uint32_t thread_id = 0;
   uint32_t depth = 0;
   bool in_luma = false;
   std::array<uint64_t, StackWalk::MAX_FRAMES> frames;
};

struct SampledThread
{
   uint32_t id = 0;
   HANDLE handle = nullptr;
   const void* block = nullptr;
   uint64_t created = UINT64_MAX;
   uint64_t cycles = 0;
   uint64_t cycle_delta = 0;
   std::string name;
   const std::atomic<uint32_t>* luma_depth = nullptr;
   bool selected = false;
   bool seen = false;
};

struct Request
{
   uint32_t id = 0;
   std::string kind;
   int64_t from = 0;
   int64_t to = 0;
   uint64_t frame = 0;
   float frame_ms = 0.f;
   float median_ms = 0.f;
};

struct Event
{
   const char* kind = nullptr;
   uint64_t caller = 0;
   uint32_t thread_id = 0;
   int64_t start = 0;
   int64_t end = 0;
   std::string detail;
   std::array<uint64_t, 24> stack = {};
   uint32_t stack_depth = 0;
};

struct Culprit
{
   uint64_t samples = 0;
   uint32_t hitches = 0;
};

// Owned exclusively by the sampler thread (except `stop`)
struct Session
{
   Config config;
   std::atomic<bool> stop = false;
   int64_t started = 0;
   std::filesystem::path folder;
   std::vector<Sample> ring;
   size_t next = 0;
   size_t count = 0;
   std::vector<SampledThread> threads;
   StackWalk::ModuleTable modules;
   std::unordered_map<uint64_t, StackWalk::Function> resolved;
   std::unordered_map<uint64_t, std::string> names;
   std::unordered_map<uint64_t, bool> waits;
   std::unordered_map<std::string, Culprit> culprits;
   std::unordered_map<std::string, Culprit> wait_culprits;
   std::map<std::string, uint32_t> causes;
   // Drained from event_mutex on the sampler thread so game threads never contend on report/summary locks
   std::deque<Event> events;
   std::map<std::string_view, EventSummary> session_event_counts;
   std::unordered_map<std::string, uint32_t> request_counts;
};

// Lock order: lifecycle_mutex -> state_mutex; event_mutex is a leaf lock (never held with state_mutex)
std::mutex lifecycle_mutex;
// Never destroyed: at process exit the OS has already ended the sampler, but the std::thread would still be joinable,
// and its static destructor (run from the CRT's onexit table on DLL_PROCESS_DETACH) calls std::terminate.
std::thread& sampler_thread = *new std::thread;

std::mutex state_mutex;
std::shared_ptr<Session> session;
std::vector<Request> requests;
std::vector<std::shared_ptr<const Report>> reports;
std::vector<FunctionCount> culprit_list;
std::vector<FunctionCount> wait_culprit_list;
std::vector<FunctionCount> cause_list;
std::vector<EventSummary> session_event_list;
std::vector<FunctionCount> repeated_request_list;
uint32_t unique_request_count = 0;
Config current_config;
std::filesystem::path current_folder;

// Leaf lock solely for fast event ingestion from arbitrary game threads
std::mutex event_mutex;
std::vector<Event> pending_events;

std::atomic<bool> recording = false;
std::atomic<float> hitch_factor = 2.f;
std::atomic<float> hitch_min_extra_ms = 8.f;
std::atomic<uint32_t> next_id = 0;
std::atomic<uint32_t> hitch_count = 0;
std::atomic<uint32_t> mark_count = 0;
std::atomic<uint32_t> sampled_threads = 0;
std::atomic<uint32_t> samples_per_second = 0;
std::atomic<float> sampler_load = 0.f;
std::atomic<uint32_t> sampler_thread_id = 0;

// Presenting-thread frame history (written only by OnPresent)
std::atomic<uint32_t> present_thread_id = 0;
std::atomic<uint64_t> frame_count = 0;
std::atomic<uint64_t> frames_since_start = 0;
std::atomic<float> median_frame_ms = 0.f;
std::atomic<float> last_frame_ms = 0.f;
std::atomic<float> worst_frame_ms = 0.f;
int64_t last_present = 0;
std::array<float, FRAME_HISTORY> frame_history = {};
size_t frame_history_next = 0;
size_t frame_history_count = 0;

Config Clamp(Config config)
{
   config.factor = std::clamp(config.factor, 1.2f, 20.f);
   config.min_extra_ms = std::clamp(config.min_extra_ms, 0.f, 1000.f);
   config.rate_hz = std::clamp(config.rate_hz, 50u, 4000u);
   config.max_threads = std::clamp(config.max_threads, 1u, 32u);
   return config;
}

std::filesystem::path GetSessionFolder()
{
   SYSTEMTIME time;
   GetLocalTime(&time);
   return System::Paths::GetDump() / L"Hitches" /
      std::format(L"{:04}{:02}{:02}-{:02}{:02}{:02}", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
}

uint64_t ToUint64(const FILETIME& time)
{
   return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

void DrainEvents(Session& state)
{
   std::vector<Event> incoming;
   {
      std::scoped_lock lock(event_mutex);
      if (pending_events.empty())
         return;
      incoming.swap(pending_events);
   }
   for (Event& event : incoming)
   {
      const std::string_view kind_view(event.kind);
      EventSummary& summary = state.session_event_counts[kind_view];
      if (summary.kind.empty())
         summary.kind = event.kind;
      summary.count++;
      const float ms = float(ToMs(event.end - event.start));
      summary.total_ms += ms;
      summary.max_ms = std::max(summary.max_ms, ms);
      if (!event.detail.empty() && (state.request_counts.size() < MAX_REQUEST_DETAILS || state.request_counts.contains(event.detail)))
         state.request_counts[event.detail]++;
      state.events.push_back(std::move(event));
      if (state.events.size() > MAX_EVENTS)
         state.events.pop_front();
   }
}

void RefreshThreads(Session& state)
{
   const DWORD process = GetCurrentProcessId();
   const DWORD self = GetCurrentThreadId();
   const uint32_t sampler = sampler_thread_id.load(std::memory_order_relaxed);
   HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
   if (snapshot == INVALID_HANDLE_VALUE)
      return;
   for (SampledThread& thread : state.threads)
      thread.seen = false;
   THREADENTRY32 entry = {.dwSize = sizeof(entry)};
   for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
   {
      if (entry.th32OwnerProcessID != process || entry.th32ThreadID == self || entry.th32ThreadID == sampler)
         continue;
      auto it = std::ranges::find(state.threads, entry.th32ThreadID, &SampledThread::id);
      if (it == state.threads.end())
      {
         HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
         if (!handle)
            continue;
         SampledThread thread = {.id = entry.th32ThreadID, .handle = handle, .block = StackWalk::GetThreadBlock(handle)};
         FILETIME created, exited, kernel, user;
         if (GetThreadTimes(handle, &created, &exited, &kernel, &user))
            thread.created = ToUint64(created);
         QueryThreadCycleTime(handle, &thread.cycles);
         state.threads.push_back(std::move(thread));
         it = std::prev(state.threads.end());
      }
      it->seen = true;
   }
   CloseHandle(snapshot);

   std::erase_if(state.threads, [](SampledThread& thread) {
      if (thread.seen)
         return false;
      CloseHandle(thread.handle);
      return true;
   });
   for (SampledThread& thread : state.threads)
   {
      uint64_t cycles = thread.cycles;
      QueryThreadCycleTime(thread.handle, &cycles);
      thread.cycle_delta = cycles - thread.cycles;
      thread.cycles = cycles;
      thread.selected = false;
   }

   const auto main = std::ranges::min_element(state.threads, {}, &SampledThread::created);
   const uint32_t present_id = present_thread_id;
   std::vector<SampledThread*> order;
   order.reserve(state.threads.size());
   for (SampledThread& thread : state.threads)
      order.push_back(&thread);
   std::ranges::sort(order, [&](const SampledThread* a, const SampledThread* b) {
      const bool a_first = (main != state.threads.end() && a == &*main) || a->id == present_id;
      const bool b_first = (main != state.threads.end() && b == &*main) || b->id == present_id;
      if (a_first != b_first)
         return a_first;
      return a->cycle_delta > b->cycle_delta;
   });
   uint32_t selected = 0;
   for (SampledThread* thread : order)
   {
      const bool always = (main != state.threads.end() && thread == &*main) || thread->id == present_id;
      if (selected >= state.config.max_threads || (!always && thread->cycle_delta == 0))
         break;
      thread->selected = true;
      selected++;
      if (!thread->luma_depth)
         thread->luma_depth = Hooks::Scope::FindPublishedDepth(thread->id);
      if (thread->name.empty())
         thread->name = ThreadNames::Get(thread->id);
   }
   sampled_threads = selected;
}

const StackWalk::Function& ResolveCached(Session& state, uint64_t address, bool return_address)
{
   const uint64_t key = address * 2 + (return_address ? 1 : 0);
   const auto it = state.resolved.find(key);
   if (it != state.resolved.end())
      return it->second;
   return state.resolved.emplace(key, StackWalk::Resolve(state.modules, address, return_address)).first->second;
}

const std::string& NameCached(Session& state, const StackWalk::Function& function)
{
   const uint64_t key = function.GetKey();
   const auto it = state.names.find(key);
   if (it != state.names.end())
      return it->second;
   return state.names.emplace(key, StackWalk::Describe(state.modules, function)).first->second;
}

bool IsWaitCached(Session& state, const StackWalk::Function& function)
{
   const uint64_t key = function.GetKey();
   const auto it = state.waits.find(key);
   if (it != state.waits.end())
      return it->second;
   return state.waits.emplace(key, StackWalk::IsWait(state.modules, function)).first->second;
}

bool IsSystem(const Session& state, const StackWalk::Function& function)
{
   return function.module >= 0 && state.modules.modules[size_t(function.module)].system;
}

template <typename Key>
std::vector<FunctionCount> Top(const std::map<Key, uint32_t>& counts, const std::function<std::string(const Key&)>& name, uint32_t total, size_t max)
{
   std::vector<std::pair<Key, uint32_t>> sorted(counts.begin(), counts.end());
   std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
   if (sorted.size() > max)
      sorted.resize(max);
   std::vector<FunctionCount> result;
   result.reserve(sorted.size());
   for (const auto& [key, samples] : sorted)
      result.push_back({.function = name(key), .samples = samples, .percent = total ? 100.f * float(samples) / float(total) : 0.f});
   return result;
}

ThreadReport BuildThread(Session& state, uint32_t thread_id, const std::vector<const Sample*>& samples, uint32_t main_id, uint32_t present_id)
{
   ThreadReport report = {.thread_id = thread_id, .samples = uint32_t(samples.size())};
   if (const auto it = std::ranges::find(state.threads, thread_id, &SampledThread::id); it != state.threads.end())
      report.name = it->name;
   if (thread_id == main_id)
      report.role = "main";
   else if (thread_id == present_id)
      report.role = "present";

   std::map<uint64_t, uint32_t> self;
   std::map<uint64_t, uint32_t> inclusive;
   std::map<std::pair<uint64_t, uint64_t>, uint32_t> waits;

   struct StackEntry
   {
      uint32_t count = 0;
      const Sample* sample = nullptr;
   };

   std::unordered_map<uint64_t, StackEntry> stacks;
   std::unordered_map<uint64_t, StackWalk::Function> functions;
   std::map<int32_t, uint32_t> modules;
   std::vector<uint64_t> keys;
   std::vector<int32_t> sample_modules;
   for (const Sample* sample : samples)
   {
      keys.clear();
      sample_modules.clear();
      uint64_t hash = 14695981039346656037ull;
      for (uint32_t i = 0; i < sample->depth; i++)
      {
         const StackWalk::Function& function = ResolveCached(state, sample->frames[i], i > 0);
         const uint64_t key = function.GetKey();
         functions.emplace(key, function);
         keys.push_back(key);
         if (std::ranges::find(sample_modules, function.module) == sample_modules.end())
            sample_modules.push_back(function.module);
         hash = (hash ^ key) * 1099511628211ull;
      }
      if (sample->in_luma)
         report.luma_samples++;
      const StackWalk::Function& top = functions[keys.front()];
      if (!IsWaitCached(state, top))
      {
         report.busy_samples++;
         self[keys.front()]++;
      }
      else
      {
         uint64_t caller = keys.front();
         for (uint64_t key : keys)
         {
            if (!IsSystem(state, functions[key]))
            {
               caller = key;
               break;
            }
         }
         waits[{caller, keys.front()}]++;
      }
      for (size_t i = 0; i < keys.size(); i++)
      {
         if (std::find(keys.begin(), keys.begin() + ptrdiff_t(i), keys[i]) == keys.begin() + ptrdiff_t(i))
            inclusive[keys[i]]++;
      }
      for (int32_t module : sample_modules)
         modules[module]++;
      StackEntry& stack = stacks[hash];
      stack.count++;
      stack.sample = stack.sample ? stack.sample : sample;
   }

   const std::function<std::string(const uint64_t&)> name = [&](const uint64_t& key) { return NameCached(state, functions[key]); };
   report.self = Top(self, name, report.samples, MAX_SELF);
   report.inclusive = Top(inclusive, name, report.samples, MAX_INCLUSIVE);
   report.modules = Top<int32_t>(
      modules,
      [&](const int32_t& module) { return module >= 0 && size_t(module) < state.modules.modules.size() ? state.modules.modules[size_t(module)].name : std::string("?"); },
      report.samples, MAX_MODULES);
   report.waits = Top<std::pair<uint64_t, uint64_t>>(
      waits, [&](const std::pair<uint64_t, uint64_t>& key) { return std::format("{} <- {}", name(key.first), name(key.second)); }, report.samples, MAX_WAITS);

   std::vector<std::pair<uint64_t, StackEntry>> sorted_stacks(stacks.begin(), stacks.end());
   std::ranges::sort(sorted_stacks, [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
   if (sorted_stacks.size() > MAX_STACKS)
      sorted_stacks.resize(MAX_STACKS);
   for (const auto& [hash, entry] : sorted_stacks)
   {
      StackCount stack = {.samples = entry.count, .percent = 100.f * float(entry.count) / float(report.samples)};
      for (uint32_t i = 0; i < entry.sample->depth; i++)
         stack.frames.push_back(StackWalk::DescribeAddress(state.modules, entry.sample->frames[i], i > 0));
      report.stacks.push_back(std::move(stack));
   }
   return report;
}

void AddCulprits(std::unordered_map<std::string, Culprit>& culprits, const std::vector<FunctionCount>& counts)
{
   for (const FunctionCount& count : counts)
   {
      Culprit& culprit = culprits[count.function];
      culprit.samples += count.samples;
      culprit.hitches++;
   }
}

std::vector<FunctionCount> TopCulprits(const std::unordered_map<std::string, Culprit>& culprits)
{
   std::vector<std::pair<std::string, Culprit>> sorted(culprits.begin(), culprits.end());
   std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.samples > b.second.samples; });
   if (sorted.size() > MAX_CULPRITS)
      sorted.resize(MAX_CULPRITS);
   uint64_t total = 0;
   for (const auto& [name, culprit] : culprits)
      total += culprit.samples;
   std::vector<FunctionCount> result;
   for (const auto& [name, culprit] : sorted)
      result.push_back({.function = std::format("{} ({} hitches)", name, culprit.hitches),
         .samples = uint32_t(culprit.samples),
         .percent = total ? 100.f * float(culprit.samples) / float(total) : 0.f});
   return result;
}

constexpr std::array SHADER_COMPILER_MODULES = {std::string_view("nvgpucomp64.dll"), std::string_view("amdxc64.dll"), std::string_view("igc64.dll"),
   std::string_view("dxcompiler.dll"), std::string_view("d3dcompiler_47.dll"), std::string_view("d3dcompiler_43.dll")};
constexpr std::array GPU_DRIVER_MODULES = {std::string_view("nvwgf2umx.dll"), std::string_view("nvwgf2um.dll"), std::string_view("amdxx64.dll"),
   std::string_view("atidxx64.dll"), std::string_view("igd12umd64.dll"), std::string_view("igd10iumd64.dll"), std::string_view("d3d12core.dll"),
   std::string_view("d3d11.dll")};
constexpr std::array UPSCALER_MODULES = {std::string_view("nvngx_dlss.dll"), std::string_view("_nvngx.dll"), std::string_view("nvngx_dlssg.dll"),
   std::string_view("libxess.dll"), std::string_view("libxess_dx11.dll"), std::string_view("amd_fidelityfx_dx12.dll"),
   std::string_view("amd_fidelityfx_upscaler_dx12.dll"), std::string_view("amd_fidelityfx_framegeneration_dx12.dll")};
constexpr std::array GPU_MEMORY_FUNCTIONS = {std::string_view("win32u.dll!NtGdiDdDDILock2"), std::string_view("win32u.dll!NtGdiDdDDIUnlock2"),
   std::string_view("win32u.dll!NtGdiDdDDICreateAllocation"), std::string_view("win32u.dll!NtGdiDdDDIDestroyAllocation2"),
   std::string_view("win32u.dll!NtGdiDdDDIMakeResident"), std::string_view("win32u.dll!NtGdiDdDDIEvict"),
   std::string_view("win32u.dll!NtGdiDdDDIReclaimAllocations2"), std::string_view("win32u.dll!NtGdiDdDDIOfferAllocations")};
constexpr std::array FILE_IO_FUNCTIONS = {std::string_view("ntdll.dll!NtReadFile"), std::string_view("ntdll.dll!NtCreateFile"),
   std::string_view("ntdll.dll!NtOpenFile"), std::string_view("ntdll.dll!NtQueryAttributesFile"),
   std::string_view("ntdll.dll!NtQueryFullAttributesFile"), std::string_view("ntdll.dll!NtWriteFile")};
constexpr std::array LOCK_FUNCTIONS = {std::string_view("ntdll.dll!RtlEnterCriticalSection"), std::string_view("ntdll.dll!RtlAcquireSRWLockExclusive"),
   std::string_view("ntdll.dll!RtlAcquireSRWLockShared")};
constexpr std::array GPU_WAIT_FUNCTIONS = {std::string_view("win32u.dll!NtGdiDdDDIWaitForSynchronizationObjectFromCpu")};

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
   return a.size() == b.size() && std::ranges::equal(a, b, [](char x, char y) { return std::tolower(uint8_t(x)) == std::tolower(uint8_t(y)); });
}

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix)
{
   return text.size() >= prefix.size() && EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

template <size_t N>
float GetModulePercent(const ThreadReport& thread, const std::array<std::string_view, N>& names)
{
   float percent = 0.f;
   for (const FunctionCount& module : thread.modules)
      if (std::ranges::any_of(names, [&](std::string_view name) { return EqualsIgnoreCase(module.function, name); }))
         percent = std::max(percent, module.percent);
   return percent;
}

// Sums mutually exclusive leaf syscalls/lock functions on the thread's inclusive list (clamped to 100%)
template <size_t N>
float GetFunctionPercentSum(const ThreadReport& thread, const std::array<std::string_view, N>& names)
{
   float percent = 0.f;
   for (const FunctionCount& function : thread.inclusive)
      if (std::ranges::any_of(names, [&](std::string_view name) { return std::string_view(function.function).starts_with(name); }))
         percent += function.percent;
   return std::min(percent, 100.f);
}

float GetLumaPercent(const ThreadReport& thread)
{
   return thread.samples ? 100.f * float(thread.luma_samples) / float(thread.samples) : 0.f;
}

float GetBusyPercent(const ThreadReport& thread)
{
   return thread.samples ? 100.f * float(thread.busy_samples) / float(thread.samples) : 0.f;
}

std::string GetThreadLabel(const ThreadReport& thread)
{
   if (!thread.name.empty())
      return thread.name;
   return thread.role.empty() ? std::format("thread {}", thread.thread_id) : thread.role;
}

bool IsFrameThread(const ThreadReport& thread)
{
   return !thread.role.empty() || thread.name.find("Render") != std::string::npos || thread.name.find("RHI") != std::string::npos ||
      thread.name.find("GameThread") != std::string::npos;
}

struct Finding
{
   std::string_view cause;
   const ThreadReport* thread = nullptr;
   float percent = 0.f;
   std::string_view what;
};

template <typename PercentOf>
Finding FindMax(const Report& report, bool frame_threads_only, PercentOf&& percent_of)
{
   Finding found;
   for (const ThreadReport& thread : report.threads)
   {
      if (frame_threads_only && !IsFrameThread(thread))
         continue;
      if (const float percent = percent_of(thread); percent > found.percent)
      {
         found.thread = &thread;
         found.percent = percent;
      }
   }
   return found;
}

float GetGpuWaitPercent(const ThreadReport& thread)
{
   float percent = GetFunctionPercentSum(thread, GPU_WAIT_FUNCTIONS);
   // Add driver waits on OS objects (skip ones already counted via NtGdiDdDDIWaitForSynchronizationObjectFromCpu)
   for (const FunctionCount& wait : thread.waits)
   {
      if (wait.function.find("NtGdiDdDDIWaitForSynchronizationObjectFromCpu") != std::string::npos)
         continue;
      if (std::ranges::any_of(GPU_DRIVER_MODULES, [&](std::string_view module) { return StartsWithIgnoreCase(wait.function, module); }))
         percent += wait.percent;
   }
   return std::min(percent, 100.f);
}

void Classify(Report& report)
{
   std::optional<Finding> cause;
   for (const EventReport& event : report.events)
   {
      const float overlap = std::min(event.at_ms + event.ms, report.window_ms) - std::max(event.at_ms, 0.f);
      const auto thread = std::ranges::find(report.threads, event.thread_id, &ThreadReport::thread_id);
      if (overlap < 0.3f * report.window_ms || thread == report.threads.end() || !IsFrameThread(*thread))
         continue;
      if (!cause || overlap > cause->percent * report.window_ms / 100.f)
         cause = Finding{event.kind, &*thread, 100.f * overlap / report.window_ms, "in a recorded call of this kind"};
   }
   const auto rule = [&](std::string_view name, float threshold, bool frame_threads_only, std::string_view what, auto&& percent_of) {
      if (cause)
         return;
      Finding found = FindMax(report, frame_threads_only, percent_of);
      if (found.thread && found.percent >= threshold)
      {
         found.cause = name;
         found.what = what;
         cause = found;
      }
   };
   rule("upscaler", 30.f, true, "in an upscaler or frame generation", [](const ThreadReport& t) { return GetModulePercent(t, UPSCALER_MODULES); });
   rule("luma", 30.f, true, "in Luma's own work", [](const ThreadReport& t) { return GetLumaPercent(t); });
   rule("shader-compile", 20.f, false, "in the shader compiler", [](const ThreadReport& t) { return GetModulePercent(t, SHADER_COMPILER_MODULES); });
   rule("gpu-memory", 25.f, false, "allocating, mapping or paging GPU memory", [](const ThreadReport& t) { return GetFunctionPercentSum(t, GPU_MEMORY_FUNCTIONS); });
   rule("gpu-wait", 30.f, true, "waiting on the GPU", [](const ThreadReport& t) { return GetGpuWaitPercent(t); });
   rule("file-io", 20.f, true, "in synchronous file access", [](const ThreadReport& t) { return GetFunctionPercentSum(t, FILE_IO_FUNCTIONS); });
   rule("lock-contention", 30.f, true, "waiting for a lock", [](const ThreadReport& t) { return GetFunctionPercentSum(t, LOCK_FUNCTIONS); });
   rule("main-thread-cpu", 70.f, true, "busy", [](const ThreadReport& t) { return t.role == "main" ? GetBusyPercent(t) : 0.f; });
   rule("render-thread-cpu", 70.f, true, "busy", [](const ThreadReport& t) { return t.role != "main" ? GetBusyPercent(t) : 0.f; });
   if (!cause)
   {
      uint32_t busy_workers = 0;
      float frame_busy = 0.f;
      const ThreadReport* busiest_worker = nullptr;
      for (const ThreadReport& thread : report.threads)
      {
         if (IsFrameThread(thread))
            frame_busy = std::max(frame_busy, GetBusyPercent(thread));
         else if (GetBusyPercent(thread) >= 50.f)
         {
            busy_workers++;
            if (!busiest_worker || thread.busy_samples > busiest_worker->busy_samples)
               busiest_worker = &thread;
         }
      }
      if (busy_workers >= 2 && frame_busy < 50.f)
         cause = Finding{"waiting-on-workers", busiest_worker, GetBusyPercent(*busiest_worker), "busy, with other workers"};
      else if (frame_busy < 25.f)
         cause = Finding{"idle", nullptr, frame_busy, "every frame thread mostly waiting or sleeping (pacing, present, or work on an unsampled thread)"};
      else
         cause = Finding{"mixed", nullptr, frame_busy, "no single sign"};
   }
   report.cause = std::string(cause->cause);

   std::string summary = cause->thread ? std::format("{} {:.0f}% {}", GetThreadLabel(*cause->thread), cause->percent, cause->what)
                                       : std::format("{} ({:.0f}% for the busiest frame thread)", cause->what, cause->percent);
   if (cause->thread && !cause->thread->self.empty() && GetBusyPercent(*cause->thread) >= 25.f)
      summary += std::format(", mostly in {}", cause->thread->self.front().function);
   for (const ThreadReport& thread : report.threads)
   {
      if (!IsFrameThread(thread))
         continue;
      summary += std::format(" | {} {:.0f}% busy", GetThreadLabel(thread), GetBusyPercent(thread));
      if (thread.luma_samples)
         summary += std::format(" ({:.0f}% Luma)", GetLumaPercent(thread));
      if (!thread.waits.empty())
         summary += std::format(", waits {:.0f}% in {}", thread.waits.front().percent, thread.waits.front().function);
   }
   size_t others = 0;
   for (const ThreadReport& thread : report.threads)
   {
      if (IsFrameThread(thread) || GetBusyPercent(thread) < 25.f || others++ >= SUMMARY_OTHER_THREADS)
         continue;
      summary += std::format(" | {} {:.0f}% busy{}", GetThreadLabel(thread), GetBusyPercent(thread),
         thread.self.empty() ? std::string() : std::format(" in {}", thread.self.front().function));
   }
   report.summary = std::move(summary);
}

std::shared_ptr<Report> BuildReport(Session& state, const Request& request)
{
   DrainEvents(state);
   auto report = std::make_shared<Report>();
   report->id = request.id;
   report->kind = request.kind;
   report->frame = request.frame;
   report->at_seconds = ToMs(request.to - state.started) / 1000.0;
   report->frame_ms = request.frame_ms;
   report->median_ms = request.median_ms;
   report->window_ms = float(ToMs(request.to - request.from));
   report->rate_hz = state.config.rate_hz;

   std::unordered_map<uint32_t, std::vector<const Sample*>> by_thread;
   const size_t size = state.ring.size();
   for (size_t i = 0; i < state.count; i++)
   {
      const Sample& sample = state.ring[(state.next + size - state.count + i) % size];
      if (sample.ticks >= request.from && sample.ticks <= request.to && sample.depth > 0)
         by_thread[sample.thread_id].push_back(&sample);
   }
   const auto main = std::ranges::min_element(state.threads, {}, &SampledThread::created);
   const uint32_t main_id = main != state.threads.end() ? main->id : 0;
   const uint32_t present_id = present_thread_id;
   for (const auto& [thread_id, samples] : by_thread)
      report->threads.push_back(BuildThread(state, thread_id, samples, main_id, present_id));
   std::ranges::sort(report->threads, [](const ThreadReport& a, const ThreadReport& b) {
      const bool a_role = !a.role.empty();
      const bool b_role = !b.role.empty();
      if (a_role != b_role)
         return a_role;
      return a.busy_samples > b.busy_samples;
   });

   std::vector<Event> window_events;
   const int64_t lookback_from = request.from - FromMs(EVENT_LOOKBACK_MS);
   for (const Event& event : state.events)
      if (event.end >= lookback_from && event.start <= request.to)
         window_events.push_back(event);
   std::ranges::sort(window_events, {}, &Event::start);

   std::map<std::string_view, EventSummary> summaries;
   for (const Event& event : window_events)
   {
      EventSummary& summary = summaries[event.kind];
      if (summary.kind.empty())
         summary.kind = event.kind;
      summary.count++;
      summary.in_window += event.end >= request.from ? 1 : 0;
      const float ms = float(ToMs(event.end - event.start));
      summary.total_ms += ms;
      summary.max_ms = std::max(summary.max_ms, ms);
   }
   for (auto& [kind, summary] : summaries)
      report->event_summary.push_back(std::move(summary));

   {
      std::map<std::string_view, size_t> kept_per_kind;
      std::vector<Event> kept;
      for (auto it = window_events.rbegin(); it != window_events.rend() && kept.size() < MAX_EVENT_REPORTS; ++it)
         if (kept_per_kind[it->kind]++ < MAX_EVENT_REPORTS_PER_KIND)
            kept.push_back(std::move(*it));
      std::ranges::reverse(kept);
      window_events = std::move(kept);
   }

   static const std::string LUMA_MODULE = Utils::Strings::ToUtf8(System::Modules::GetPath(System::Modules::GetSelf()).filename());
   for (const Event& event : window_events)
   {
      EventReport described = {.kind = event.kind,
         .caller = StackWalk::DescribeAddress(state.modules, event.caller, true),
         .detail = event.detail,
         .thread_id = event.thread_id,
         .at_ms = float(ToMs(event.start - request.from)),
         .ms = float(ToMs(event.end - event.start))};
      for (uint32_t i = 0; i < event.stack_depth; i++)
      {
         const StackWalk::Function function = StackWalk::Resolve(state.modules, event.stack[i], true);
         if (function.module >= 0 && size_t(function.module) < state.modules.modules.size() &&
             EqualsIgnoreCase(state.modules.modules[size_t(function.module)].name, LUMA_MODULE))
            continue;
         described.stack.push_back(StackWalk::DescribeAddress(state.modules, event.stack[i], true));
      }
      report->events.push_back(std::move(described));
   }

   Classify(*report);
   if (report->kind == "hitch")
   {
      state.causes[report->cause]++;
      for (const ThreadReport& thread : report->threads)
      {
         AddCulprits(state.culprits, thread.self);
         AddCulprits(state.wait_culprits, thread.waits);
      }
   }

   std::error_code error;
   std::filesystem::create_directories(state.folder, error);
   const std::filesystem::path path = state.folder / std::format(L"{}_{:04}.json", report->kind == "hitch" ? L"hitch" : L"mark", report->id);
   report->file = Utils::Strings::ToUtf8(path);
   if (std::ofstream file(path, std::ios::binary); file)
      file << Utils::Json::Write(*report);
   else
      Log::Warning("Profile: couldn't write {}", report->file);
   return report;
}

void ProcessRequests(const std::shared_ptr<Session>& state)
{
   std::vector<Request> pending;
   {
      std::scoped_lock lock(state_mutex);
      if (session.get() != state.get() || requests.empty())
         return;
      pending.swap(requests);
   }
   for (const Request& request : pending)
   {
      std::shared_ptr<Report> report = BuildReport(*state, request);
      Log::Info("Profile: {} {} ({:.1f} ms, median {:.1f} ms): {}: {} -> {}", report->kind, report->id, report->frame_ms, report->median_ms,
         report->cause, report->summary, report->file);
      std::vector<FunctionCount> culprits = TopCulprits(state->culprits);
      std::vector<FunctionCount> wait_culprits = TopCulprits(state->wait_culprits);
      uint32_t total_hitches = 0;
      for (const auto& [name, count] : state->causes)
         total_hitches += count;
      std::vector<FunctionCount> causes;
      for (const auto& [name, count] : state->causes)
         causes.push_back({.function = name, .samples = count, .percent = total_hitches ? 100.f * float(count) / float(total_hitches) : 0.f});
      std::ranges::sort(causes, std::greater{}, &FunctionCount::samples);

      std::scoped_lock lock(state_mutex);
      if (session.get() != state.get())
         return;
      reports.push_back(std::move(report));
      if (reports.size() > MAX_REPORTS)
         reports.erase(reports.begin());
      culprit_list = std::move(culprits);
      wait_culprit_list = std::move(wait_culprits);
      cause_list = std::move(causes);
   }
}

void RefreshRequestLists(const std::shared_ptr<Session>& state)
{
   DrainEvents(*state);
   std::vector<EventSummary> kinds;
   kinds.reserve(state->session_event_counts.size());
   for (const auto& [kind, summary] : state->session_event_counts)
      kinds.push_back(summary);
   const uint32_t unique = uint32_t(state->request_counts.size());
   std::vector<std::pair<std::string, uint32_t>> repeated;
   for (const auto& [detail, count] : state->request_counts)
      if (count > 1)
         repeated.emplace_back(detail, count);
   std::ranges::sort(repeated, [](const auto& a, const auto& b) { return a.second > b.second; });
   if (repeated.size() > MAX_REPEATED_REQUESTS)
      repeated.resize(MAX_REPEATED_REQUESTS);
   std::vector<FunctionCount> list;
   list.reserve(repeated.size());
   for (auto& [detail, count] : repeated)
      list.push_back({.function = std::move(detail), .samples = count});

   std::scoped_lock lock(state_mutex);
   if (session.get() != state.get())
      return;
   session_event_list = std::move(kinds);
   repeated_request_list = std::move(list);
   unique_request_count = unique;
}

void Run(std::shared_ptr<Session> state)
{
   sampler_thread_id.store(GetCurrentThreadId(), std::memory_order_relaxed);
   SetThreadDescription(GetCurrentThread(), L"Luma Hitch Sampler");
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
   state->ring.resize(size_t(double(state->config.rate_hz) * HISTORY_SECONDS) * state->config.max_threads);
   StackWalk::Refresh(state->modules);
   HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
   const LONGLONG period = -LONGLONG(10'000'000 / state->config.rate_hz);
   int64_t last_threads = 0;
   int64_t last_modules = GetTicks();
   int64_t second_start = GetTicks();
   int64_t busy = 0;
   uint32_t second_samples = 0;
   while (!state->stop)
   {
      if (timer)
      {
         LARGE_INTEGER due = {.QuadPart = period};
         SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0);
         WaitForSingleObject(timer, INFINITE);
      }
      else
         Sleep(1);
      const int64_t now = GetTicks();
      if (ToMs(now - last_threads) >= THREAD_REFRESH_SECONDS * 1000.0)
      {
         RefreshThreads(*state);
         last_threads = now;
      }
      if (ToMs(now - last_modules) >= MODULE_REFRESH_SECONDS * 1000.0)
      {
         if (StackWalk::Refresh(state->modules))
         {
            state->resolved.clear();
            state->names.clear();
            state->waits.clear();
         }
         last_modules = now;
      }
      const int64_t tick_start = GetTicks();
      for (const SampledThread& thread : state->threads)
      {
         if (!thread.selected)
            continue;
         Sample& sample = state->ring[state->next];
         sample.depth = StackWalk::Capture(thread.handle, thread.block, sample.frames, state->modules);
         if (sample.depth == 0)
            continue;
         sample.in_luma = thread.luma_depth && thread.luma_depth->load(std::memory_order_relaxed) > 0;
         sample.ticks = GetTicks();
         sample.thread_id = thread.id;
         state->next = (state->next + 1) % state->ring.size();
         state->count = std::min(state->count + 1, state->ring.size());
         second_samples++;
      }
      const int64_t tick_end = GetTicks();
      busy += tick_end - tick_start;
      ProcessRequests(state);
      if (ToMs(tick_end - second_start) >= 1000.0)
      {
         RefreshRequestLists(state);
         samples_per_second = uint32_t(double(second_samples) * 1000.0 / ToMs(tick_end - second_start));
         sampler_load = float(double(busy) / double(tick_end - second_start));
         second_start = tick_end;
         busy = 0;
         second_samples = 0;
      }
   }
   for (SampledThread& thread : state->threads)
      CloseHandle(thread.handle);
   if (timer)
      CloseHandle(timer);
   sampler_thread_id.store(0, std::memory_order_relaxed);
}

float GetMedian()
{
   std::array<float, FRAME_HISTORY> sorted = frame_history;
   const auto middle = sorted.begin() + ptrdiff_t(frame_history_count / 2);
   std::nth_element(sorted.begin(), middle, sorted.begin() + ptrdiff_t(frame_history_count));
   return *middle;
}

void Queue(Request request)
{
   std::scoped_lock lock(state_mutex);
   requests.push_back(std::move(request));
}

void StopLocked()
{
   {
      std::scoped_lock lock(state_mutex);
      if (session)
         session->stop = true;
      session = nullptr;
   }
   recording = false;
   if (sampler_thread.joinable())
      sampler_thread.join();
   sampled_threads = 0;
   samples_per_second = 0;
   sampler_load = 0.f;
}
} // namespace

void Start(const Config& config, const std::filesystem::path& folder)
{
   std::scoped_lock lifecycle_lock(lifecycle_mutex);
   StopLocked();

   auto state = std::make_shared<Session>();
   state->config = Clamp(config);
   state->started = GetTicks();
   state->folder = folder.empty() ? GetSessionFolder() : folder;
   {
      std::scoped_lock lock(event_mutex);
      pending_events.clear();
   }
   {
      std::scoped_lock lock(state_mutex);
      session = state;
      requests.clear();
      reports.clear();
      culprit_list.clear();
      wait_culprit_list.clear();
      cause_list.clear();
      session_event_list.clear();
      repeated_request_list.clear();
      unique_request_count = 0;
      current_config = state->config;
      current_folder = state->folder;
   }
   hitch_count = 0;
   mark_count = 0;
   frames_since_start = 0;
   worst_frame_ms = 0.f;
   hitch_factor = state->config.factor;
   hitch_min_extra_ms = state->config.min_extra_ms;
   recording = true;
   Log::Info("Profile: recording hitches ({} Hz, {} threads, > {:.1f}x median and +{:.1f} ms) into {}", state->config.rate_hz,
      state->config.max_threads, state->config.factor, state->config.min_extra_ms, Utils::Strings::ToUtf8(state->folder));
   sampler_thread = std::thread(&Run, std::move(state));
}

void Stop()
{
   std::scoped_lock lifecycle_lock(lifecycle_mutex);
   StopLocked();
}

bool IsRecording()
{
   return recording.load(std::memory_order_relaxed);
}

void OnPresent()
{
   const int64_t now = GetTicks();
   present_thread_id = GetCurrentThreadId();
   if (last_present == 0)
   {
      last_present = now;
      return;
   }
   const float frame_ms = float(ToMs(now - last_present));
   const float median_ms = frame_history_count >= FRAME_HISTORY / 4 ? GetMedian() : 0.f;
   frame_history[frame_history_next] = frame_ms;
   frame_history_next = (frame_history_next + 1) % FRAME_HISTORY;
   frame_history_count = std::min(frame_history_count + 1, FRAME_HISTORY);
   const uint64_t frame = ++frame_count;
   last_frame_ms = frame_ms;
   median_frame_ms = median_ms;
   if (recording.load(std::memory_order_relaxed))
   {
      const uint64_t frames = ++frames_since_start;
      worst_frame_ms = std::max(worst_frame_ms.load(), frame_ms);
      if (frames > WARMUP_FRAMES && median_ms > 0.f && frame_ms > median_ms * hitch_factor && frame_ms > median_ms + hitch_min_extra_ms)
      {
         const uint32_t id = ++next_id;
         hitch_count++;
         Queue({.id = id, .kind = "hitch", .from = last_present - FromMs(median_ms), .to = now, .frame = frame, .frame_ms = frame_ms, .median_ms = median_ms});
      }
   }
   last_present = now;
}

void Mark(float seconds)
{
   if (!recording.load(std::memory_order_relaxed))
      return;
   const int64_t now = GetTicks();
   const uint32_t id = ++next_id;
   mark_count++;
   Queue({.id = id,
      .kind = "mark",
      .from = now - FromMs(double(std::clamp(seconds, 0.05f, float(HISTORY_SECONDS))) * 1000.0),
      .to = now,
      .frame = frame_count,
      .frame_ms = last_frame_ms,
      .median_ms = median_frame_ms});
}

void RecordEvent(const char* kind, const void* caller, int64_t start_ticks, int64_t end_ticks, std::string_view detail, bool capture_stack)
{
   if (!recording.load(std::memory_order_relaxed))
      return;
   Event event = {.kind = kind, .caller = uint64_t(caller), .thread_id = GetCurrentThreadId(), .start = start_ticks, .end = end_ticks, .detail = std::string(detail)};
   if (capture_stack)
      event.stack_depth = RtlCaptureStackBackTrace(0, DWORD(event.stack.size()), reinterpret_cast<void**>(event.stack.data()), nullptr);
   std::scoped_lock lock(event_mutex);
   if (pending_events.size() < MAX_EVENTS)
      pending_events.push_back(std::move(event));
}

Status GetStatus()
{
   Status status = {.available = true,
      .recording = recording,
      .frames = frame_count,
      .median_ms = median_frame_ms,
      .last_ms = last_frame_ms,
      .worst_ms = worst_frame_ms,
      .hitches = hitch_count,
      .marks = mark_count,
      .sampled_threads = sampled_threads,
      .samples_per_second = samples_per_second,
      .sampler_load = sampler_load};
   std::scoped_lock lock(state_mutex);
   status.config = current_config;
   status.folder = Utils::Strings::ToUtf8(current_folder);
   status.culprits = culprit_list;
   status.wait_culprits = wait_culprit_list;
   status.causes = cause_list;
   status.session_events = session_event_list;
   status.repeated_requests = repeated_request_list;
   status.unique_requests = unique_request_count;
   return status;
}

std::vector<std::shared_ptr<const Report>> GetReports()
{
   std::scoped_lock lock(state_mutex);
   return reports;
}

std::shared_ptr<const Report> GetReport(uint32_t id)
{
   std::scoped_lock lock(state_mutex);
   const auto it = std::ranges::find_if(reports, [&](const std::shared_ptr<const Report>& report) { return report->id == id; });
   return it != reports.end() ? *it : nullptr;
}
#else
void Start(const Config&, const std::filesystem::path&) {}

void Stop() {}

bool IsRecording()
{
   return false;
}

void OnPresent() {}

void Mark(float) {}

void RecordEvent(const char*, const void*, int64_t, int64_t, std::string_view, bool) {}

Status GetStatus()
{
   return {};
}

std::vector<std::shared_ptr<const Report>> GetReports()
{
   return {};
}

std::shared_ptr<const Report> GetReport(uint32_t)
{
   return nullptr;
}
#endif
} // namespace HitchRecorder
} // namespace Profile
} // namespace Luma
