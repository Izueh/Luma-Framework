#include "Engine/UE/ConsoleManager.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "Log/Log.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Engine {
namespace UE {
namespace Console {
namespace {
struct Section
{
   const uint8_t* begin = nullptr;
   size_t size = 0;
   bool executable = false;
};

struct ExecutableLayout
{
   const uint8_t* base = nullptr;
   size_t size = 0;
   std::vector<Section> code_sections;
   std::vector<Section> data_sections;
};

// Stock UE4 registration names used to find the shared console manager slot.
constexpr std::array SINGLETON_SCAN_ANCHORS = {
   std::wstring_view(L"r.ScreenPercentage"),
   std::wstring_view(L"r.SetRes"),
   std::wstring_view(L"r.VSync"),
   std::wstring_view(L"t.MaxFPS"),
   std::wstring_view(L"r.Streaming.PoolSize"),
   std::wstring_view(L"r.Streaming.UseFixedPoolSize"),
   std::wstring_view(L"r.Streaming.AmortizeCPUToGPUCopy"),
   std::wstring_view(L"r.Streaming.FramesForFullUpdate"),
};

// Lock order: never held with another lock
std::mutex mutex;
bool scanned_manager = false;
ExecutableLayout executable;
void** manager_slot = nullptr;
std::unordered_map<std::wstring, Variable> variable_cache;

struct TrackedRecord
{
   std::string name;
   void** data_slot = nullptr;
   Value target = int32_t(0);
};

std::mutex tracked_mutex;
std::vector<TrackedRecord> tracked_variables;
std::once_flag register_provider_once;

bool ReadExecutableLayout(HMODULE module, ExecutableLayout& out)
{
#ifndef _WIN64
   // The singleton and registration scans below require RIP-relative x64 code.
   (void)module;
   (void)out;
   return false;
#else
   if (!module)
      return false;
   const auto* base = reinterpret_cast<const uint8_t*>(module);
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE)
      return false;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
      return false;

   out.base = base;
   out.size = nt->OptionalHeader.SizeOfImage;
   out.code_sections.clear();
   out.data_sections.clear();

   const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
   for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++)
   {
      const IMAGE_SECTION_HEADER& header = sections[i];
      const size_t section_size = header.Misc.VirtualSize ? header.Misc.VirtualSize : header.SizeOfRawData;
      if (section_size == 0 || size_t(header.VirtualAddress) + section_size > out.size)
         continue;
      const Section section = {
         .begin = base + header.VirtualAddress,
         .size = section_size,
         .executable = (header.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0,
      };
      if (section.executable)
         out.code_sections.push_back(section);
      else if ((header.Characteristics & IMAGE_SCN_MEM_READ) != 0)
         out.data_sections.push_back(section);
   }
   return !out.code_sections.empty() && !out.data_sections.empty();
#endif
}

// Finds every exact null-terminated UTF-16LE occurrence of `text` in readable data sections
std::vector<uintptr_t> FindWideStrings(const ExecutableLayout& layout, std::wstring_view text)
{
   std::vector<uintptr_t> results;
   if (text.empty())
      return results;
   const size_t byte_len = (text.size() + 1) * sizeof(wchar_t);
   const auto* needle = reinterpret_cast<const uint8_t*>(text.data());

   for (const Section& section : layout.data_sections)
   {
      if (section.size < byte_len)
         continue;
      const uint8_t* ptr = section.begin;
      const uint8_t* const end = section.begin + section.size - byte_len;
      while (ptr <= end)
      {
         const void* match = std::memchr(ptr, needle[0], size_t(end - ptr) + 1);
         if (!match)
            break;
         const auto* candidate = static_cast<const uint8_t*>(match);
         if (std::memcmp(candidate, needle, text.size() * sizeof(wchar_t)) == 0 &&
            candidate[text.size() * sizeof(wchar_t)] == 0 &&
            candidate[text.size() * sizeof(wchar_t) + 1] == 0)
         {
            // Ensure it isn't the suffix of a longer wide string
            const bool starts_clean = candidate < section.begin + 2 || (candidate[-2] == 0 && candidate[-1] == 0);
            if (starts_clean)
               results.push_back(reinterpret_cast<uintptr_t>(candidate));
         }
         ptr = candidate + 1;
      }
   }
   return results;
}

// Scans executable sections for x64 `LEA reg64, [rip + disp32]` targeting `target`
std::vector<const uint8_t*> FindRipLeaRefs(const ExecutableLayout& layout, uintptr_t target)
{
   std::vector<const uint8_t*> refs;
   for (const Section& section : layout.code_sections)
   {
      if (section.size < 7)
         continue;
      const uint8_t* const begin = section.begin;
      const size_t limit = section.size - 7;
      for (size_t i = 0; i <= limit; i++)
      {
         // REX.W (0x48 or 0x4C) + 0x8D (LEA) + ModRM (mod=00, rm=101 -> RIP-relative)
         if ((begin[i] == 0x48 || begin[i] == 0x4C) && begin[i + 1] == 0x8D && (begin[i + 2] & 0xC7) == 0x05)
         {
            int32_t disp = 0;
            std::memcpy(&disp, begin + i + 3, sizeof(disp));
            const uintptr_t resolved = reinterpret_cast<uintptr_t>(begin + i + 7) + intptr_t(disp);
            if (resolved == target)
               refs.push_back(begin + i);
         }
      }
   }
   return refs;
}

bool IsInsideExecutable(const ExecutableLayout& layout, uintptr_t address)
{
   const uintptr_t base = reinterpret_cast<uintptr_t>(layout.base);
   return address >= base && address + sizeof(void*) <= base + layout.size;
}

bool IsInsideCode(const ExecutableLayout& layout, uintptr_t address)
{
   for (const Section& section : layout.code_sections)
   {
      const uintptr_t begin = reinterpret_cast<uintptr_t>(section.begin);
      if (address >= begin && address < begin + section.size)
         return true;
   }
   return false;
}

// Looks backward up to `window` bytes from `ref` for `MOV reg64, [rip + disp32]` loading FConsoleManager::Singleton.
// UE4 TAutoConsoleVariable initializers emit: `mov rcx, [Singleton]; test rcx, rcx; jnz +; call SetupSingleton; mov rcx, [Singleton]`.
std::vector<uintptr_t> FindPrecedingGlobalLoads(const ExecutableLayout& layout, const uint8_t* ref, size_t window = 96)
{
   std::vector<uintptr_t> globals;
   const uint8_t* start = ref;
   for (const Section& section : layout.code_sections)
   {
      if (ref >= section.begin && ref < section.begin + section.size)
      {
         const size_t avail = size_t(ref - section.begin);
         start = ref - std::min(avail, window);
         break;
      }
   }
   if (start + 7 > ref)
      return globals;
   for (const uint8_t* p = start; p + 7 <= ref; p++)
   {
      // MOV reg64, [rip + disp32]: 48 8B <modrm: 00 xxx 101> <disp32> or 4C 8B ...
      if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8B && (p[2] & 0xC7) == 0x05)
      {
         int32_t disp = 0;
         std::memcpy(&disp, p + 3, sizeof(disp));
         const uintptr_t target = reinterpret_cast<uintptr_t>(p + 7) + intptr_t(disp);
         if (IsInsideExecutable(layout, target))
            globals.push_back(target);
      }
   }
   return globals;
}

// Walks forward from a TAutoConsoleVariable's string LEA to extract the two global stores:
//   1. `mov [rip + disp], rax` right after `IConsoleManager::RegisterConsoleVariable` -> IConsoleVariable**
//   2. `mov [rip + disp], rax` right after `IConsoleVariable::AsVariableInt/Float` (+0x38 / +0x40) -> TConsoleVariableData<T>**
Variable ParseRegistrationSite(const ExecutableLayout& layout, const uint8_t* lea_ref, size_t window = 192)
{
   const uint8_t* end = lea_ref;
   for (const Section& section : layout.code_sections)
   {
      if (lea_ref >= section.begin && lea_ref < section.begin + section.size)
      {
         const size_t remain = size_t((section.begin + section.size) - lea_ref);
         end = lea_ref + std::min(remain, window);
         break;
      }
   }

   Variable var;
   bool saw_register_call = false;
   bool saw_as_var_call = false;
   for (const uint8_t* p = lea_ref + 7; p + 7 <= end; p++)
   {
      if (p[0] == 0xC3)
         break;

      // Virtual call via [rax + disp8]: FF 50 <disp8> (or [rcx/rdx/r8/r9 + disp8]: FF 51/52/...)
      if (p[0] == 0xFF && (p[1] & 0xF8) == 0x50)
      {
         const uint8_t slot_offset = p[2];
         if (!saw_register_call)
         {
            // RegisterConsoleVariable: float (+0x08), int (+0x10), string (+0x18) in UE4
            if (slot_offset == 0x08)
            {
               var.kind = ValueKind::Float;
               saw_register_call = true;
            }
            else if (slot_offset == 0x10)
            {
               var.kind = ValueKind::Int;
               saw_register_call = true;
            }
            else if (slot_offset == 0x18)
            {
               var.kind = ValueKind::String;
               saw_register_call = true;
            }
         }
         else if (var.object_slot && !saw_as_var_call)
         {
            // AsVariableInt (+0x38) or AsVariableFloat (+0x40)
            if (slot_offset == 0x38)
            {
               var.kind = ValueKind::Int;
               saw_as_var_call = true;
            }
            else if (slot_offset == 0x40)
            {
               var.kind = ValueKind::Float;
               saw_as_var_call = true;
            }
         }
      }

      // `mov [rip + disp32], rax`: 48 89 05 <disp32>
      if (p[0] == 0x48 && p[1] == 0x89 && p[2] == 0x05)
      {
         int32_t disp = 0;
         std::memcpy(&disp, p + 3, sizeof(disp));
         const uintptr_t target = reinterpret_cast<uintptr_t>(p + 7) + intptr_t(disp);
         if (IsInsideExecutable(layout, target))
         {
            if (saw_register_call && !var.object_slot)
               var.object_slot = reinterpret_cast<void**>(target);
            else if (saw_as_var_call && !var.data_slot)
            {
               var.data_slot = reinterpret_cast<void**>(target);
               break;
            }
         }
      }
   }
   return var;
}

void EnsureManagerScanned()
{
   if (scanned_manager)
      return;
   scanned_manager = true;
   if (!ReadExecutableLayout(GetModuleHandleW(nullptr), executable))
      return;

   // Vote for FConsoleManager::Singleton across multiple stock UE4 cvar initializers.
   // Inside each TAutoConsoleVariable initializer, Singleton is loaded twice (before and after SetupSingleton),
   // and every anchor cvar loads the exact same global pointer.
   std::unordered_map<uintptr_t, uint32_t> votes;
   for (std::wstring_view anchor : SINGLETON_SCAN_ANCHORS)
   {
      const std::vector<uintptr_t> strings = FindWideStrings(executable, anchor);
      std::unordered_map<uintptr_t, bool> seen_for_anchor;
      for (uintptr_t str_addr : strings)
      {
         for (const uint8_t* ref : FindRipLeaRefs(executable, str_addr))
         {
            const std::vector<uintptr_t> loads = FindPrecedingGlobalLoads(executable, ref);
            // Prefer globals loaded twice in the same 96-byte prologue (null-check + post-init reload)
            for (size_t i = 0; i < loads.size(); i++)
            {
               for (size_t j = i + 1; j < loads.size(); j++)
               {
                  if (loads[i] == loads[j])
                     seen_for_anchor[loads[i]] = true;
               }
            }
         }
      }
      for (const auto& [addr, _] : seen_for_anchor)
         votes[addr]++;
   }

   uintptr_t best_addr = 0;
   uint32_t best_votes = 0;
   for (const auto& [addr, count] : votes)
   {
      if (count > best_votes)
      {
         best_votes = count;
         best_addr = addr;
      }
   }

   if (best_addr != 0 && best_votes >= 2)
   {
      manager_slot = reinterpret_cast<void**>(best_addr);
      const uintptr_t rva = best_addr - reinterpret_cast<uintptr_t>(executable.base);
      Log::Info("UE::Console: located FConsoleManager::Singleton at +0x{:X} ({} anchor matches)", rva, best_votes);
   }
   else
   {
      Log::Warning("UE::Console: FConsoleManager::Singleton not found (best anchor matches: {})", best_votes);
   }
}

bool SafeReadPtr(void** slot, void*& out)
{
   if (!slot)
      return false;
   SIZE_T read = 0;
   return ReadProcessMemory(GetCurrentProcess(), slot, &out, sizeof(out), &read) && read == sizeof(out) && out != nullptr;
}

bool SafeReadI32(const void* address, int32_t& out)
{
   SIZE_T read = 0;
   return ReadProcessMemory(GetCurrentProcess(), address, &out, sizeof(out), &read) && read == sizeof(out);
}

bool SafeReadShadowedI32(const void* data, int32_t& out_gt, int32_t& out_rt)
{
   int32_t pair[2] = {};
   SIZE_T read = 0;
   if (!ReadProcessMemory(GetCurrentProcess(), data, pair, sizeof(pair), &read) || read != sizeof(pair))
      return false;
   out_gt = pair[0];
   out_rt = pair[1];
   return true;
}

Value DecodeValueBits(int32_t bits, const Value& target_type)
{
   return std::holds_alternative<float>(target_type) ? Value(std::bit_cast<float>(bits)) : Value(bits);
}

bool ValuesMatch(const Value& a, const Value& b)
{
   if (a.index() != b.index())
      return false;
   if (std::holds_alternative<float>(a))
      return std::fabs(std::get<float>(a) - std::get<float>(b)) <= 1e-4f;
   return std::get<int32_t>(a) == std::get<int32_t>(b);
}

std::string FormatValue(const Value& v)
{
   return std::visit(
      [](auto x) {
         if constexpr (std::is_same_v<decltype(x), float>)
            return std::format("{:g}", x);
         else
            return std::format("{}", x);
      },
      v);
}

std::vector<Trace::PropertyEntry> CollectTrackedPropertyEntries()
{
   const std::vector<TrackedVariable> tracked = GetTracked();
   std::vector<Trace::PropertyEntry> entries;
   entries.reserve(tracked.size());
   for (const TrackedVariable& v : tracked)
   {
      Trace::PropertyEntry entry;
      entry.name = v.name;
      entry.expected = FormatValue(v.target);
      if (!v.live_game_thread || !v.live_render_thread)
      {
         entry.value = "?";
         entry.status = "unreadable";
      }
      else if (ValuesMatch(*v.live_game_thread, *v.live_render_thread))
      {
         entry.value = FormatValue(*v.live_game_thread);
         entry.status = v.matches ? "ok" : "drifted";
      }
      else
      {
         entry.value = std::format("GT={} / RT={}", FormatValue(*v.live_game_thread), FormatValue(*v.live_render_thread));
         entry.status = "drifted";
      }
      entries.push_back(std::move(entry));
   }
   return entries;
}

void WriteShadowedSlots(void* data, Value value)
{
   // TConsoleVariableData<T> holds ShadowedValue[2] ([0] = GameThread, [1] = RenderThread)
   const int32_t bits = std::visit([](auto v) { return std::bit_cast<int32_t>(v); }, value);
   auto* slots = static_cast<int32_t*>(data);
   std::atomic_ref<int32_t>(slots[0]).store(bits, std::memory_order_relaxed);
   std::atomic_ref<int32_t>(slots[1]).store(bits, std::memory_order_relaxed);
}

bool LockVariablePriority(void** object_slot)
{
   constexpr uint32_t ECVF_SET_BY_MASK = 0xFF000000u;
   constexpr uint32_t ECVF_SET_BY_LUMA = 0x7F000000u;
   void* obj = nullptr;
   void* vtable_ptr = nullptr;
   void* get_flags_ptr = nullptr;
   void* set_flags_ptr = nullptr;
   if (!SafeReadPtr(object_slot, obj) || !SafeReadPtr(reinterpret_cast<void**>(obj), vtable_ptr))
      return false;
   auto** vtable = static_cast<void**>(vtable_ptr);
   // UE4 IConsoleObject vtable: GetFlags at +0x18 (slot 3), SetFlags at +0x20 (slot 4)
   if (!SafeReadPtr(vtable + 3, get_flags_ptr) || !SafeReadPtr(vtable + 4, set_flags_ptr))
      return false;
   if (!IsInsideCode(executable, reinterpret_cast<uintptr_t>(get_flags_ptr)) || !IsInsideCode(executable, reinterpret_cast<uintptr_t>(set_flags_ptr)))
      return false;

   using GetFlagsFn = uint32_t(__fastcall*)(const void*);
   using SetFlagsFn = void(__fastcall*)(void*, uint32_t);
   const uint32_t current = reinterpret_cast<GetFlagsFn>(get_flags_ptr)(obj);
   const uint32_t locked = (current & ~ECVF_SET_BY_MASK) | ECVF_SET_BY_LUMA;
   if (locked != current)
      reinterpret_cast<SetFlagsFn>(set_flags_ptr)(obj, locked);
   return true;
}
} // namespace

void* GetManager()
{
   std::scoped_lock lock(mutex);
   EnsureManagerScanned();
   void* manager = nullptr;
   return SafeReadPtr(manager_slot, manager) ? manager : nullptr;
}

Variable FindVariable(std::wstring_view name)
{
   std::scoped_lock lock(mutex);
   EnsureManagerScanned();
   if (!manager_slot)
      return {};

   const std::wstring key(name);
   if (const auto it = variable_cache.find(key); it != variable_cache.end())
      return it->second;

   const uintptr_t manager_addr = reinterpret_cast<uintptr_t>(manager_slot);
   Variable found;
   for (uintptr_t str_addr : FindWideStrings(executable, name))
   {
      for (const uint8_t* ref : FindRipLeaRefs(executable, str_addr))
      {
         const std::vector<uintptr_t> loads = FindPrecedingGlobalLoads(executable, ref);
         bool references_manager = false;
         for (uintptr_t g : loads)
         {
            if (g == manager_addr)
            {
               references_manager = true;
               break;
            }
         }
         if (!references_manager)
            continue;
         found = ParseRegistrationSite(executable, ref);
         if (found.data_slot)
            break;
      }
      if (found.data_slot)
         break;
   }

   variable_cache.emplace(key, found);
   return found;
}

template <typename T>
   requires std::is_same_v<T, int32_t> || std::is_same_v<T, float>
std::optional<T> Get(std::wstring_view name)
{
   const Variable var = FindVariable(name);
   void* data = nullptr;
   if (!SafeReadPtr(var.data_slot, data))
      return std::nullopt;
   int32_t bits = 0;
   if (!SafeReadI32(data, bits))
      return std::nullopt;
   return std::bit_cast<T>(bits);
}

template std::optional<int32_t> Get<int32_t>(std::wstring_view name);
template std::optional<float> Get<float>(std::wstring_view name);

bool Set(std::wstring_view name, Value value, bool lock)
{
   const Variable var = FindVariable(name);
   void* data = nullptr;
   if (!SafeReadPtr(var.data_slot, data))
      return false;
   WriteShadowedSlots(data, value);
   if (lock && !LockVariablePriority(var.object_slot))
      Log::Warning("UE::Console: could not lock priority for {}", Utils::Strings::ToUtf8(name));

   std::call_once(register_provider_once, [] { Trace::RegisterPropertyProvider("Engine CVars", &CollectTrackedPropertyEntries); });
   const std::string utf8_name = Utils::Strings::ToUtf8(name);
   std::scoped_lock tracked_lock(tracked_mutex);
   const auto it = std::ranges::find(tracked_variables, utf8_name, &TrackedRecord::name);
   if (it != tracked_variables.end())
   {
      it->data_slot = var.data_slot;
      it->target = value;
   }
   else
   {
      tracked_variables.push_back({utf8_name, var.data_slot, value});
   }
   return true;
}

ApplyResult Apply(std::span<const CVar> cvars)
{
   ApplyResult result;
   if (cvars.empty() || !GetManager())
      return result;

   for (const CVar& cvar : cvars)
   {
      if (cvar.name.empty())
         continue;
      result.attempted++;
      const bool updated = std::visit(
         [&](auto target) {
            const auto prev = Get<decltype(target)>(cvar.name);
            if (!prev || (cvar.mode == ApplyMode::AtLeast && *prev >= target) || (cvar.mode == ApplyMode::AtMost && *prev <= target) ||
               !Set(cvar.name, target, cvar.lock))
               return false;
            Log::Info("UE::Console: {} {} -> {}", Utils::Strings::ToUtf8(cvar.name), *prev, target);
            return true;
         },
         cvar.value);
      if (updated)
         result.applied++;
   }
   return result;
}

std::vector<TrackedVariable> GetTracked()
{
   std::vector<TrackedRecord> snapshot;
   {
      std::scoped_lock lock(tracked_mutex);
      snapshot = tracked_variables;
   }
   std::vector<TrackedVariable> results;
   results.reserve(snapshot.size());
   for (const TrackedRecord& rec : snapshot)
   {
      TrackedVariable item;
      item.name = rec.name;
      item.target = rec.target;
      void* data = nullptr;
      int32_t gt_bits = 0;
      int32_t rt_bits = 0;
      if (SafeReadPtr(rec.data_slot, data) && SafeReadShadowedI32(data, gt_bits, rt_bits))
      {
         item.live_game_thread = DecodeValueBits(gt_bits, rec.target);
         item.live_render_thread = DecodeValueBits(rt_bits, rec.target);
         item.matches = ValuesMatch(*item.live_game_thread, rec.target) && ValuesMatch(*item.live_render_thread, rec.target);
      }
      results.push_back(std::move(item));
   }
   return results;
}
} // namespace Console
} // namespace UE
} // namespace Engine
} // namespace Luma
