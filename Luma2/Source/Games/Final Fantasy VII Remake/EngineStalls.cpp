#include "EngineStalls.hpp"

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <safetyhook.hpp>

#include "Log/Log.hpp"

namespace FF7R {
namespace EngineStalls {
namespace {
// Verified FF7R Steam (ff7remake_.exe) RVAs.
// The D3D12 upload allocator (lock at +1992) allocates a committed page under its lock when full; skipping end-of-frame
// spare-page release when that lock is taken prevents RHI-thread stalls behind streaming allocations.
constexpr uintptr_t RVA_END_FRAME_TRIM_WAIT = 0x1F62D6F;  // `lea rcx,[rdi+7C8h]; call EnterCriticalSection` after TryEnter failed
constexpr uintptr_t RVA_END_FRAME_AFTER_TRIM = 0x1F62E56; // first instruction after the trim's LeaveCriticalSection
constexpr uint8_t TRIM_WAIT_BYTES[] = {0x48, 0x8D, 0x8F, 0xC8, 0x07, 0x00, 0x00, 0xFF, 0x15};
constexpr uint8_t AFTER_TRIM_BYTES[] = {0x49, 0x8B, 0x5E, 0x08}; // mov rbx, [r14+8]

// OS page allocator free path: called while holding the binned allocator lock, causing main-thread contention
// when streaming workers call VirtualFree(MEM_RELEASE).
constexpr uintptr_t RVA_CACHED_OS_PAGE_FREE = 0x1C31590;
constexpr uint8_t CACHED_OS_PAGE_FREE_BYTES[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20};

uintptr_t g_base = 0;
safetyhook::MidHook g_mid_trim_wait;
safetyhook::InlineHook g_hook_cached_os_page_free;

std::atomic<bool> g_skip_contended_trim{false};

constexpr size_t ASYNC_FREE_RING_CAPACITY = 4096;
constexpr size_t ASYNC_FREE_RING_MASK = ASYNC_FREE_RING_CAPACITY - 1;
void* g_async_free_ring[ASYNC_FREE_RING_CAPACITY] = {};
size_t g_async_free_head = 0;
size_t g_async_free_tail = 0;
SRWLOCK g_async_free_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_async_free_cv = CONDITION_VARIABLE_INIT;
HANDLE g_async_free_thread = nullptr;

DWORD WINAPI AsyncVirtualFreeThread(LPVOID)
{
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
   SetThreadDescription(GetCurrentThread(), L"Luma FF7R Async VirtualFree");
   void* batch[16];
   for (;;)
   {
      size_t count = 0;
      AcquireSRWLockExclusive(&g_async_free_lock);
      while (g_async_free_head == g_async_free_tail)
         SleepConditionVariableSRW(&g_async_free_cv, &g_async_free_lock, INFINITE, 0);
      while (g_async_free_head != g_async_free_tail && count < 16)
      {
         batch[count++] = g_async_free_ring[g_async_free_head];
         g_async_free_head = (g_async_free_head + 1) & ASYNC_FREE_RING_MASK;
      }
      ReleaseSRWLockExclusive(&g_async_free_lock);
      for (size_t i = 0; i < count; ++i)
         VirtualFree(batch[i], 0, MEM_RELEASE);
   }
}

void DeferVirtualFree(void* ptr)
{
   if (!ptr)
      return;
   AcquireSRWLockExclusive(&g_async_free_lock);
   const size_t next_tail = (g_async_free_tail + 1) & ASYNC_FREE_RING_MASK;
   if (g_async_free_thread && next_tail != g_async_free_head)
   {
      g_async_free_ring[g_async_free_tail] = ptr;
      g_async_free_tail = next_tail;
      ReleaseSRWLockExclusive(&g_async_free_lock);
      WakeConditionVariable(&g_async_free_cv);
      return;
   }
   ReleaseSRWLockExclusive(&g_async_free_lock);
   VirtualFree(ptr, 0, MEM_RELEASE);
}

struct CachedOSPageAllocator
{
   struct FreeBlock
   {
      void* ptr;
      uint64_t size;
   };
   FreeBlock blocks[64];
   uint32_t count;
   uint32_t total_bytes;
};

void __fastcall Hook_CachedOSPageFree(CachedOSPageAllocator* self, void* ptr, uint64_t size)
{
   if (!ptr)
      return;
   if (size > 0x1000000)
   {
      DeferVirtualFree(ptr);
      return;
   }
   while (self->count > 0 && (self->count >= 64 || uint64_t(self->total_bytes) + size > 0x4000000))
   {
      void* victim = self->blocks[0].ptr;
      self->total_bytes -= uint32_t(self->blocks[0].size);
      --self->count;
      if (self->count > 0)
         std::memmove(&self->blocks[0], &self->blocks[1], size_t(self->count) * sizeof(CachedOSPageAllocator::FreeBlock));
      DeferVirtualFree(victim);
   }
   self->blocks[self->count] = {ptr, size};
   self->total_bytes += uint32_t(size);
   ++self->count;
}

bool BytesMatch(uintptr_t addr, const uint8_t* bytes, size_t count)
{
   __try
   {
      return std::memcmp(reinterpret_cast<const void*>(addr), bytes, count) == 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

// Runs only when end of frame found the FastAllocator lock taken: skip this frame's spare-page release instead of waiting for it
// (it only frees memory).
void MidHook_TrimWait(SafetyHookContext& ctx)
{
   if (g_skip_contended_trim.load(std::memory_order_relaxed))
      ctx.rip = g_base + RVA_END_FRAME_AFTER_TRIM;
}

bool IsExpectedFF7RExe(HMODULE mod)
{
   wchar_t path[MAX_PATH] = {};
   if (GetModuleFileNameW(mod, path, MAX_PATH) == 0)
      return false;
   const std::wstring_view sv(path);
   const size_t slash = sv.find_last_of(L"\\/");
   const std::wstring_view filename = slash != std::wstring_view::npos ? sv.substr(slash + 1) : sv;
   if (filename.size() != 14 || _wcsnicmp(filename.data(), L"ff7remake_.exe", 14) != 0)
      return false;
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const uint8_t*>(mod) + dos->e_lfanew);
   return dos->e_magic == IMAGE_DOS_SIGNATURE && nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage > RVA_END_FRAME_AFTER_TRIM + 0x100;
}
} // namespace

void SetSkipContendedPageTrim(bool enabled)
{
   if (g_skip_contended_trim.exchange(enabled, std::memory_order_relaxed) != enabled)
      Luma::Log::Info("[Stalls] End-of-frame upload page release {} when its lock is taken", enabled ? "skipped" : "waits");
}

void Install()
{
   HMODULE exe = GetModuleHandleW(nullptr);
   if (!exe || !IsExpectedFF7RExe(exe))
   {
      Luma::Log::Warning("[Stalls] Skipping: unexpected executable");
      return;
   }
   g_base = reinterpret_cast<uintptr_t>(exe);

   if (BytesMatch(g_base + RVA_END_FRAME_TRIM_WAIT, TRIM_WAIT_BYTES, sizeof(TRIM_WAIT_BYTES)) &&
       BytesMatch(g_base + RVA_END_FRAME_AFTER_TRIM, AFTER_TRIM_BYTES, sizeof(AFTER_TRIM_BYTES)))
   {
      if (auto res = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + RVA_END_FRAME_TRIM_WAIT), &MidHook_TrimWait))
         g_mid_trim_wait = std::move(*res);
      else
         Luma::Log::Warning("[Stalls] Failed to hook the end-of-frame page release (+0x{:X})", RVA_END_FRAME_TRIM_WAIT);
   }
   else
   {
      Luma::Log::Warning("[Stalls] End-of-frame page release code differs from the expected build; not hooked");
   }

   if (BytesMatch(g_base + RVA_CACHED_OS_PAGE_FREE, CACHED_OS_PAGE_FREE_BYTES, sizeof(CACHED_OS_PAGE_FREE_BYTES)))
   {
      g_async_free_thread = CreateThread(nullptr, 0, &AsyncVirtualFreeThread, nullptr, 0, nullptr);
      if (auto res = safetyhook::InlineHook::create(reinterpret_cast<void*>(g_base + RVA_CACHED_OS_PAGE_FREE),
             reinterpret_cast<void*>(&Hook_CachedOSPageFree)))
         g_hook_cached_os_page_free = std::move(*res);
      else
         Luma::Log::Warning("[Stalls] Failed to hook OS page free (+0x{:X})", RVA_CACHED_OS_PAGE_FREE);
   }
   else
   {
      Luma::Log::Warning("[Stalls] OS page free code differs from the expected build; not hooked");
   }
   Luma::Log::Info("[Stalls] Ready (page release hook {}, async OS page free {})", g_mid_trim_wait.enabled() ? "on" : "missing",
      g_hook_cached_os_page_free.enabled() ? "on" : "missing");
}
} // namespace EngineStalls
} // namespace FF7R
