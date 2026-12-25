#include "Hooks/HookScope.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

#include <Windows.h>

namespace Luma {
namespace Hooks {
namespace Scope {
namespace {

constexpr size_t MAX_IGNORED_MODULES = 16;

struct ModuleRange
{
   std::atomic<uintptr_t> begin = 0;
   std::atomic<uintptr_t> end = 0;
};

thread_local uint32_t depth = 0;
thread_local bool third_party_work = false;

#if DEVELOPMENT
// One slot per thread that ever opened a scope, never freed (a thread that exits leaves its slot behind; a later thread with the same id
// gets a new one and FindPublishedDepth searches newest-first).
struct PublishedDepth
{
   std::atomic<uint32_t> thread_id = 0;
   std::atomic<uint32_t> depth = 0;
};

constexpr size_t MAX_PUBLISHED_THREADS = 4096;
std::array<PublishedDepth, MAX_PUBLISHED_THREADS> published;
std::atomic<uint32_t> published_count = 0;
thread_local PublishedDepth* published_slot = nullptr;
thread_local bool published_full = false;

void Publish()
{
   if (!published_slot)
   {
      if (published_full)
         return;
      const uint32_t index = published_count.fetch_add(1, std::memory_order_relaxed);
      if (index >= MAX_PUBLISHED_THREADS)
      {
         published_full = true;
         return;
      }
      published_slot = &published[index];
      published_slot->thread_id.store(GetCurrentThreadId(), std::memory_order_release);
   }
   // Guard against underflow when Suspension sets depth = 0 while third_party_work is active
   const uint32_t luma_depth = (third_party_work && depth > 0) ? depth - 1u : depth;
   published_slot->depth.store(luma_depth, std::memory_order_relaxed);
}
#else
void Publish() {}
#endif
std::atomic<bool> bypass = false;
std::atomic<CallerFilter> caller_filter = nullptr;
std::mutex ignored_modules_mutex;
std::array<ModuleRange, MAX_IGNORED_MODULES> ignored_modules = {};
std::atomic<uint32_t> ignored_module_count = 0;

bool GetModuleImageRange(void* module_handle, uintptr_t& begin, uintptr_t& end)
{
   if (!module_handle)
      return false;
   const auto* dos = static_cast<const IMAGE_DOS_HEADER*>(module_handle);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE)
      return false;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(static_cast<const uint8_t*>(module_handle) + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE)
      return false;
   begin = reinterpret_cast<uintptr_t>(module_handle);
   end = begin + nt->OptionalHeader.SizeOfImage;
   return end > begin;
}
} // namespace

Guard::Guard()
{
   depth++;
   Publish();
}

Guard::~Guard()
{
   depth--;
   Publish();
}

Suspension::Suspension() : depth(Scope::depth)
{
   Scope::depth = 0;
   Publish();
}

Suspension::~Suspension()
{
   Scope::depth = depth;
   Publish();
}

bool IsActive()
{
   return depth != 0 || bypass.load(std::memory_order_relaxed);
}

void SetBypass(bool value)
{
   bypass.store(value, std::memory_order_seq_cst);
}

bool IsBypassed()
{
   return bypass.load(std::memory_order_relaxed);
}

// One level of the scope's depth, so IsActive stays one check on the hot paths
void BeginThirdPartyWork()
{
   if (third_party_work)
      return;
   third_party_work = true;
   depth++;
   Publish();
}

void EndThirdPartyWork()
{
   if (!third_party_work)
      return;
   third_party_work = false;
   depth--;
   Publish();
}

bool IsThirdPartyWorkOpen()
{
   return third_party_work;
}

void SetCallerFilter(CallerFilter filter)
{
   caller_filter.store(filter, std::memory_order_release);
}

void AddIgnoredModule(void* module_handle)
{
   uintptr_t begin = 0;
   uintptr_t end = 0;
   if (!GetModuleImageRange(module_handle, begin, end))
      return;
   std::scoped_lock lock(ignored_modules_mutex);
   const uint32_t count = ignored_module_count.load(std::memory_order_relaxed);
   for (uint32_t i = 0; i < count; i++)
   {
      if (ignored_modules[i].begin.load(std::memory_order_relaxed) == begin)
         return;
   }
   for (uint32_t i = 0; i < count; i++)
   {
      if (ignored_modules[i].begin.load(std::memory_order_relaxed) == 0)
      {
         ignored_modules[i].end.store(end, std::memory_order_relaxed);
         ignored_modules[i].begin.store(begin, std::memory_order_release);
         return;
      }
   }
   if (count < MAX_IGNORED_MODULES)
   {
      ignored_modules[count].end.store(end, std::memory_order_relaxed);
      ignored_modules[count].begin.store(begin, std::memory_order_release);
      ignored_module_count.store(count + 1, std::memory_order_release);
   }
}

void RemoveIgnoredModule(void* module_handle)
{
   const auto begin = reinterpret_cast<uintptr_t>(module_handle);
   if (begin == 0)
      return;
   std::scoped_lock lock(ignored_modules_mutex);
   const uint32_t count = ignored_module_count.load(std::memory_order_relaxed);
   for (uint32_t i = 0; i < count; i++)
   {
      if (ignored_modules[i].begin.load(std::memory_order_relaxed) == begin)
      {
         ignored_modules[i].begin.store(0, std::memory_order_release);
         ignored_modules[i].end.store(0, std::memory_order_relaxed);
         return;
      }
   }
}

const std::atomic<uint32_t>* FindPublishedDepth([[maybe_unused]] uint32_t thread_id)
{
#if DEVELOPMENT
   const uint32_t count = std::min<uint32_t>(published_count.load(std::memory_order_acquire), uint32_t(MAX_PUBLISHED_THREADS));
   for (uint32_t i = count; i-- > 0;)
      if (published[i].thread_id.load(std::memory_order_acquire) == thread_id)
         return &published[i].depth;
#endif
   return nullptr;
}

bool IsIgnoredCaller(const void* caller)
{
   if (!caller)
      return false;
   const uint32_t count = ignored_module_count.load(std::memory_order_acquire);
   if (count > 0)
   {
      const auto address = reinterpret_cast<uintptr_t>(caller);
      for (uint32_t i = 0; i < count; i++)
      {
         const uintptr_t begin = ignored_modules[i].begin.load(std::memory_order_acquire);
         if (begin != 0 && address >= begin && address < ignored_modules[i].end.load(std::memory_order_relaxed))
            return true;
      }
   }
   const CallerFilter filter = caller_filter.load(std::memory_order_acquire);
   return filter && filter(caller);
}
} // namespace Scope
} // namespace Hooks
} // namespace Luma
