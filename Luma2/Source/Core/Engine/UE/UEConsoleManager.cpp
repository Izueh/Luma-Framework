#include "Engine/UE/ConsoleManager.hpp"

#include "Log/Log.hpp"
#include "System/MemoryScan.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "Utils/Strings.hpp"

#include <algorithm>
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
#include <unordered_set>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {
namespace Console {
namespace {

// Constants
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
// "TMap<FString, IConsoleObject*>" element: FString {TCHAR* Data; int32 Num; int32 Max;}, then the object
constexpr size_t element_object_offset = 0x10;
constexpr size_t max_name_length = 512;

// Types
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

struct TrackedRecord
{
   std::string name;
   Variable variable;
   Value original_gt, original_rt;
   Value target = int32_t(0);
};

struct Entry
{
   std::wstring name;
   const uint8_t* object;
};

struct Location
{
   ValueKind type = ValueKind::Unknown;
   bool is_reference = false;
   uint8_t* game_value = nullptr; // Game thread copy
   uint8_t* other_value = nullptr; // Render thread copy, or the referenced global
};

// Skips the queries of memory regions that are already known to be readable
struct ReadableCache
{
   uintptr_t begin = 0, end = 0;

   bool Check(const void* address, size_t size)
   {
      const uintptr_t first = reinterpret_cast<uintptr_t>(address);
      if (first >= begin && first + size >= first && first + size <= end)
         return true;
      if (!System::Memory::IsReadable(address, size))
         return false;
      MEMORY_BASIC_INFORMATION region{};
      if (VirtualQuery(address, &region, sizeof(region)))
      {
         begin = reinterpret_cast<uintptr_t>(region.BaseAddress);
         end = begin + region.RegionSize;
      }
      return true;
   }
};

// State
// Lock order: never held with another lock
std::mutex mutex;
bool scanned_manager = false;
ExecutableLayout executable;
void** manager_slot = nullptr;
std::unordered_map<std::wstring, Variable> variable_cache;
std::unordered_set<std::wstring> failed_scans;
std::vector<Entry> objects;
size_t map_offset = 0;
int32_t map_count = 0;

std::mutex tracked_mutex;
std::vector<TrackedRecord> tracked_variables;
std::once_flag register_provider_once;

// Helpers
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
      if (section_size == 0 || size_t(header.VirtualAddress) + section_size > out.size || !System::Memory::IsReadable(base + header.VirtualAddress, section_size))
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

bool SafeReadPtr(void** slot, void*& out)
{
   if (!slot)
      return false;
   SIZE_T read = 0;
   return ReadProcessMemory(GetCurrentProcess(), slot, &out, sizeof(out), &read) && read == sizeof(out) && out != nullptr;
}

// 1 for "return true", 0 for "return false", -1 for anything else
int GetConstantBool(const uint8_t* code)
{
   if (!code)
      return -1;
   if (code[0] == 0xB0 && code[1] == 0x01 && code[2] == 0xC3)
      return 1; // mov al, 1
   if (code[0] == 0xB8 && code[1] == 0x01 && code[2] == 0 && code[3] == 0 && code[4] == 0 && code[5] == 0xC3)
      return 1; // mov eax, 1
   if (code[0] >= 0x30 && code[0] <= 0x33 && code[1] == 0xC0 && code[2] == 0xC3)
      return 0; // xor al/eax, al/eax
   return -1;
}

// Offset of "lea rax, [rcx + displacement]; ret", or -1 (e.g. for "return nullptr")
ptrdiff_t GetReturnedMemberOffset(const uint8_t* code)
{
   if (!code || code[0] != 0x48 || code[1] != 0x8D)
      return -1;
   if (code[2] == 0x41 && code[4] == 0xC3)
      return static_cast<int8_t>(code[3]);
   if (code[2] == 0x81 && code[7] == 0xC3)
   {
      int32_t displacement;
      std::memcpy(&displacement, code + 3, sizeof(displacement));
      return displacement;
   }
   return -1;
}

bool ReturnsThis(const uint8_t* code)
{
   return code && code[0] == 0x48 && ((code[1] == 0x8B && code[2] == 0xC1) || (code[1] == 0x89 && code[2] == 0xC8)) && code[3] == 0xC3;
}

size_t GetValueSize(ValueKind type)
{
   switch (type)
   {
   case ValueKind::Bool:
      return sizeof(bool);
   case ValueKind::Int:
      return sizeof(int32_t);
   case ValueKind::Float:
      return sizeof(float);
   case ValueKind::String:
      return 0x10; // FString
   default:
      return 0;
   }
}

Location GetLocation(const uint8_t* object)
{
   Location location;
   if (!object || !System::Memory::IsReadable(object, sizeof(void*)))
      return location;
   const void* const* vtable = nullptr;
   std::memcpy(&vtable, object, sizeof(vtable));

   constexpr size_t max_slots = 20;
   int constants[max_slots];
   const uint8_t* functions[max_slots] = {};
   size_t slots = 0;
   for (; slots < max_slots; ++slots)
   {
      if (!System::Memory::IsReadable(vtable + slots, sizeof(void*)))
         break;
      functions[slots] = System::Memory::ResolveJumpThunk(vtable[slots]);
      if (!functions[slots] || !System::Memory::IsReadable(functions[slots], 16))
         break; // Past the end of the virtual table
      constants[slots] = GetConstantBool(functions[slots]);
   }

   // AsVariable(), the IsVariable<Type>() constants, the AsVariable<Type>() getters, AsCommand().
   // The constants are Bool, Int, Float and String since UE 4.24, Int, Float and String in 4.23, only Int in 4.17 to 4.22.
   ptrdiff_t data_offset = -1;
   for (const size_t types_count : {size_t(4), size_t(3), size_t(1)})
   {
      const size_t getters_count = (std::max)(types_count, size_t(3));
      for (size_t i = 0; i + 1 + types_count + getters_count < slots && location.type == ValueKind::Unknown; ++i)
      {
         const std::span types(constants + i + 1, types_count);
         const std::span getters(constants + i + 1 + types_count, getters_count);
         if (!ReturnsThis(functions[i]) || constants[i + 1 + types_count + getters_count] != 0 || std::ranges::min(types) < 0)
            continue;
         size_t index = 0;
         if (types_count > 1)
         {
            if (std::ranges::count(types, 1) != 1)
               continue;
            index = size_t(std::ranges::find(types, 1) - types.begin());
         }
         else
         {
            if (size_t(std::ranges::count(getters, 0)) != getters_count - 1)
               continue;
            index = size_t(std::ranges::find_if(getters, [](int constant) { return constant != 0; }) - getters.begin());
         }
         const ptrdiff_t offset = GetReturnedMemberOffset(functions[i + 1 + types_count + index]);
         const auto type = static_cast<ValueKind>(size_t(ValueKind::String) + 1 - getters_count + index);
         if (types_count == 1 && (offset <= 0 || (types[0] == 1) != (type == ValueKind::Int)))
            continue;
         if (types_count == 3 && offset <= 0 && type == ValueKind::Int)
            return location; // 4.23 references to a bool are Int too
         location.type = type;
         data_offset = offset;
      }
   }
   if (location.type == ValueKind::Unknown)
      return location; // A command, or a variable of another kind
   const size_t value_size = GetValueSize(location.type);

   if (data_offset > 0 && data_offset <= 0x200)
   {
      auto* data = const_cast<uint8_t*>(object) + data_offset;
      if (System::Memory::IsReadable(data, value_size * 2))
      {
         location.game_value = data;
         location.other_value = data + value_size;
      }
      return location;
   }

   // "T& RefValue; T MainValue;"
   if (location.type == ValueKind::String)
      return location;
   location.is_reference = true;
   constexpr size_t first_member_offset = 0x10, max_object_size = 0x200;
   for (size_t offset = first_member_offset; offset + sizeof(void*) + value_size <= max_object_size; offset += sizeof(void*))
   {
      if (!System::Memory::IsReadable(object + offset, sizeof(void*) + value_size))
         break;
      uint8_t* reference = nullptr;
      std::memcpy(&reference, object + offset, sizeof(reference));
      if (!reference || reinterpret_cast<uintptr_t>(reference) % value_size != 0 || !System::Memory::IsModuleData(reference) ||
         !System::Memory::IsReadable(reference, value_size))
         continue;
      auto* main_value = const_cast<uint8_t*>(object) + offset + sizeof(void*);
      if (std::memcmp(reference, main_value, value_size) != 0)
         continue;
      location.game_value = main_value;
      location.other_value = reference;
      break;
   }
   return location;
}

bool ReadElement(const uint8_t* element, ReadableCache& cache, std::wstring_view& name, const uint8_t*& object)
{
   const wchar_t* data = nullptr;
   int32_t num = 0, max = 0;
   std::memcpy(&data, element, sizeof(data));
   std::memcpy(&num, element + sizeof(data), sizeof(num));
   std::memcpy(&max, element + sizeof(data) + sizeof(num), sizeof(max));
   if (num < 2 || size_t(num) > max_name_length || max < num || reinterpret_cast<uintptr_t>(data) % sizeof(wchar_t) != 0)
      return false;
   if (!cache.Check(data, size_t(num) * sizeof(wchar_t)) || data[num - 1] != 0)
      return false;
   std::memcpy(&object, element + element_object_offset, sizeof(object));
   if (!object || reinterpret_cast<uintptr_t>(object) % sizeof(void*) != 0)
      return false;
   name = {data, size_t(num - 1)};
   return true;
}

// Reads the elements of the map at the given offset of the manager, and returns their count, or 0 if it isn't the map.
// Sparse arrays have holes, which don't read as valid elements.
int32_t ReadMap(const uint8_t* manager, size_t offset, size_t stride, std::vector<Entry>* entries)
{
   struct
   {
      const uint8_t* elements;
      int32_t count, max;
   } header{};

   constexpr int32_t max_elements = 1 << 20;
   if (!ReadProcessMemory(GetCurrentProcess(), manager + offset, &header, sizeof(header), nullptr) || header.count <= 0 || header.max < header.count ||
      header.max > max_elements)
      return 0;
   const size_t checked = entries ? size_t(header.count) : (std::min)(size_t(header.count), size_t(64));
   // The game can register variables, and move the elements, during the read
   std::vector<uint8_t> elements(checked * stride);
   if (!ReadProcessMemory(GetCurrentProcess(), header.elements, elements.data(), elements.size(), nullptr))
      return 0;

   ReadableCache cache;
   size_t valid = 0;
   for (size_t i = 0; i < checked; ++i)
   {
      std::wstring_view name;
      const uint8_t* object = nullptr;
      if (!ReadElement(elements.data() + i * stride, cache, name, object))
         continue;
      ++valid;
      if (entries)
         entries->push_back({std::wstring(name), object});
   }
   return valid * 2 >= checked ? header.count : 0;
}

bool IsResolved(const Variable& var)
{
   return var.game_value || var.data_slot;
}

bool LoadObjects(void** slot, std::wstring_view anchor = {})
{
#if defined(_M_X64)
   void* pointer = nullptr;
   if (!SafeReadPtr(slot, pointer))
      return false;
   auto* manager = static_cast<const uint8_t*>(pointer);
   for (size_t offset = 8; offset <= 0x40; offset += 8)
      for (size_t stride : {size_t(0x20), size_t(0x18)})
      {
         if (!ReadMap(manager, offset, stride, nullptr))
            continue;
         std::vector<Entry> entries;
         const int32_t count = ReadMap(manager, offset, stride, &entries);
         if (!count)
            continue;
         if (!anchor.empty() && std::ranges::find(entries, anchor, &Entry::name) == entries.end())
            continue;
         if (objects.empty())
            variable_cache.clear();
         else
            std::erase_if(variable_cache, [](const auto& cached) { return !IsResolved(cached.second); });
         objects = std::move(entries);
         map_offset = offset;
         map_count = count;
         return true;
      }
#else
   (void)slot;
   (void)anchor;
#endif
   return false;
}

bool HasMapChanged()
{
   void* manager = nullptr;
   int32_t count = 0;
   return SafeReadPtr(manager_slot, manager) &&
      ReadProcessMemory(GetCurrentProcess(), static_cast<const uint8_t*>(manager) + map_offset + sizeof(void*), &count, sizeof(count), nullptr) &&
      count != map_count;
}

// A non-inlined TAutoConsoleVariable constructor loads the singleton in the callee.
void AddConstructorLoads(const uint8_t* ref, std::vector<uintptr_t>& loads)
{
   for (const auto& section : executable.code_sections)
   {
      if (ref < section.begin || ref >= section.begin + section.size)
         continue;
      auto* end = ref + std::min<size_t>(64, section.begin + section.size - ref);
      for (auto* call = ref + 7; call + 5 <= end; ++call)
      {
         if (*call != 0xE8)
            continue;
         int32_t displacement;
         std::memcpy(&displacement, call + 1, sizeof(displacement));
         auto* target = call + 5 + displacement;
         if (!IsInsideCode(executable, reinterpret_cast<uintptr_t>(target)) || !System::Memory::IsReadable(target, 192))
            continue;
         auto more = FindPrecedingGlobalLoads(executable, target + 192, 192);
         loads.insert(loads.end(), more.begin(), more.end());
      }
      break;
   }
}

// RegisterConsoleVariableRef(name, GLUTSize, help, flags) passes the address of GLUTSize in R8.
// Only follow adjacent argument setup for the call that receives the matched name in RDX.
const uint8_t* FindIntegerRef(const uint8_t* name, const uint8_t* begin, const uint8_t* end)
{
   if (name[0] != 0x48 || name[2] != 0x15)
      return nullptr;
   const auto arg_lea = [](const uint8_t* p) {
      return (p[0] == 0x48 && (p[2] == 0x0D || p[2] == 0x15) ||
                p[0] == 0x4C && (p[2] == 0x05 || p[2] == 0x0D)) &&
         p[1] == 0x8D;
   };
   const auto flags = [](const uint8_t* p) { return std::memcmp(p, "\xC7\x44\x24\x20\x20\0\0\0", 8) == 0; };
   const uint8_t* p = name;
   while (true)
   {
      if (p - begin >= 8 && flags(p - 8))
         p -= 8;
      else if (p - begin >= 7 && arg_lea(p - 7))
         p -= 7;
      else
         break;
   }
   const uint8_t* ref = nullptr;
   for (; end - p >= 8;)
   {
      if (arg_lea(p))
      {
         if (p[0] == 0x4C && p[2] == 0x05)
         {
            int32_t disp;
            std::memcpy(&disp, p + 3, sizeof(disp));
            ref = p + 7 + disp;
         }
         p += 7;
      }
      else if (flags(p))
         p += 8;
      else
         return p[0] == 0xE8 || (p[0] == 0xFF && (p[1] == 0x50 || p[1] == 0x90)) ? ref : nullptr;
   }
   return nullptr;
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
            auto loads = FindPrecedingGlobalLoads(executable, ref);
            AddConstructorLoads(ref, loads);
            for (auto address : loads)
            {
               auto** slot = reinterpret_cast<void**>(address);
               if (System::Memory::IsModuleData(slot) && LoadObjects(slot, anchor))
               {
                  manager_slot = slot;
                  const uintptr_t rva = address - reinterpret_cast<uintptr_t>(executable.base);
                  Log::Info("UE::Console: located FConsoleManager::Singleton at +0x{:X} (direct anchor match)", rva);
                  return;
               }
            }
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

template <typename T>
T* Address(const Variable& var, bool render)
{
   constexpr ValueKind kind = std::is_same_v<T, bool> ? ValueKind::Bool : std::is_same_v<T, float> ? ValueKind::Float
                                                                                                   : ValueKind::Int;
   if (var.kind != kind)
      return nullptr;
   if (var.game_value)
      return static_cast<T*>(render ? var.render_value : var.game_value);
   void* data = nullptr;
   return SafeReadPtr(var.data_slot, data) ? static_cast<T*>(data) + size_t(render) : nullptr;
}

template <typename T>
std::optional<T> Read(const Variable& var, bool render = false)
{
   T value{};
   auto* ptr = Address<T>(var, render);
   if (!ptr || !ReadProcessMemory(GetCurrentProcess(), ptr, &value, sizeof(value), nullptr))
      return {};
   return value;
}

bool Write(const Variable& var, Value gt, Value rt)
{
   return std::visit([&](auto first) {
      using T = decltype(first);
      auto* game = Address<T>(var, false);
      auto* render = Address<T>(var, true);
      if (!System::Memory::IsWritable(game, sizeof(T)) || !System::Memory::IsWritable(render, sizeof(T)) ||
         reinterpret_cast<uintptr_t>(game) % alignof(T) || reinterpret_cast<uintptr_t>(render) % alignof(T))
         return false;
      std::atomic_ref<T>(*game).store(first, std::memory_order_relaxed);
      std::atomic_ref<T>(*render).store(std::get<T>(rt), std::memory_order_relaxed);
      return true;
   },
      gt);
}

bool ValuesMatch(const Value& a, const Value& b)
{
   if (a.index() != b.index())
      return false;
   if (std::holds_alternative<float>(a))
      return std::fabs(std::get<float>(a) - std::get<float>(b)) <= 1e-4f;
   return a == b;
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

bool LockVariablePriority(const Variable& var)
{
   constexpr uint32_t ECVF_SET_BY_MASK = 0xFF000000u;
   constexpr uint32_t ECVF_SET_BY_LUMA = 0x7F000000u;
   void* obj = var.object;
   void* vtable_ptr = nullptr;
   void* get_flags_ptr = nullptr;
   void* set_flags_ptr = nullptr;
   if ((!obj && !SafeReadPtr(var.object_slot, obj)) || !SafeReadPtr(reinterpret_cast<void**>(obj), vtable_ptr))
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

std::vector<std::wstring> Enumerate()
{
   std::scoped_lock lock(mutex);
   EnsureManagerScanned();
   std::vector<std::wstring> names;
   if (LoadObjects(manager_slot))
   {
      for (const auto& entry : objects)
         names.push_back(entry.name);
      std::ranges::sort(names);
   }
   return names;
}

Variable FindVariable(std::wstring_view name)
{
   std::scoped_lock lock(mutex);
   EnsureManagerScanned();
   if (!manager_slot)
      return {};

   const std::wstring key(name);
   if (const auto it = variable_cache.find(key); it != variable_cache.end() && IsResolved(it->second))
      return it->second;

   if (objects.empty())
      LoadObjects(manager_slot);
   else if (HasMapChanged())
      LoadObjects(manager_slot, objects.front().name);
   if (const auto it = variable_cache.find(key); it != variable_cache.end())
      return it->second;

   if (!objects.empty())
   {
      auto it = std::ranges::find(objects, name, &Entry::name);
      if (it == objects.end())
         return variable_cache.emplace(key, Variable{}).first->second;
      const Location location = GetLocation(it->object);
      if (location.game_value)
      {
         Variable var{.kind = location.type, .object = const_cast<uint8_t*>(it->object), .game_value = location.game_value, .render_value = location.other_value};
         variable_cache.emplace(key, var);
         return var;
      }
   }
   if (failed_scans.contains(key))
      return variable_cache.emplace(key, Variable{}).first->second;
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
         // These older integer registrations reference a single global without a shadow array.
         if (name == L"r.LUT.Size" || name == L"RenderTargetPool.Threshold")
         {
            for (const auto& section : executable.code_sections)
            {
               if (ref < section.begin || ref >= section.begin + section.size)
                  continue;
               auto* global = FindIntegerRef(ref, section.begin, section.begin + section.size);
               int32_t size = 0;
               if (global && System::Memory::IsModuleData(global) && ReadProcessMemory(GetCurrentProcess(), global, &size, sizeof(size), nullptr) && size > 0 && size <= (name == L"r.LUT.Size" ? 256 : 16384))
               {
                  auto* value = const_cast<uint8_t*>(global);
                  found = {.kind = ValueKind::Int, .game_value = value, .render_value = value};
                  variable_cache.emplace(key, found);
                  return found;
               }
            }
         }
         found = ParseRegistrationSite(executable, ref);
         if (found.data_slot)
            break;
      }
      if (found.data_slot)
         break;
   }

   if (!IsResolved(found))
      failed_scans.insert(key);
   variable_cache.emplace(key, found);
   return found;
}

template <typename T>
   requires std::is_same_v<T, int32_t> || std::is_same_v<T, float> || std::is_same_v<T, bool>
std::optional<T> Get(std::wstring_view name)
{
   return Read<T>(FindVariable(name));
}

template std::optional<bool> Get<bool>(std::wstring_view name);
template std::optional<int32_t> Get<int32_t>(std::wstring_view name);
template std::optional<float> Get<float>(std::wstring_view name);

bool Set(std::wstring_view name, Value value, bool lock)
{
   const Variable var = FindVariable(name);

   std::call_once(register_provider_once, [] { Trace::RegisterPropertyProvider("Engine CVars", &CollectTrackedPropertyEntries); });
   const auto key = Utils::Strings::ToUtf8(name);
   {
      std::scoped_lock lock_tracked(tracked_mutex);
      auto it = std::ranges::find(tracked_variables, key, &TrackedRecord::name);
      if (it == tracked_variables.end())
      {
         if (!std::visit([&](auto target) {
                using T = decltype(target);
                auto gt = Read<T>(var), rt = Read<T>(var, true);
                if (!gt || !rt || !Write(var, value, value))
                   return false;
                tracked_variables.push_back({key, var, *gt, *rt, value});
                return true;
             },
                value))
            return false;
      }
      else
      {
         if (!Write(var, value, value))
            return false;
         it->variable = var;
         it->target = value;
      }
   }
   if (lock && !LockVariablePriority(var))
      Log::Warning("UE::Console: could not lock priority for {}", key);
   return true;
}

bool Restore(std::wstring_view name)
{
   const auto key = Utils::Strings::ToUtf8(name);
   std::scoped_lock lock(tracked_mutex);
   auto it = std::ranges::find(tracked_variables, key, &TrackedRecord::name);
   if (it == tracked_variables.end() || !Write(it->variable, it->original_gt, it->original_rt))
      return false;
   tracked_variables.erase(it);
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
      std::visit([&](auto target) {
         using T = decltype(target);
         item.live_game_thread = Read<T>(rec.variable);
         item.live_render_thread = Read<T>(rec.variable, true);
      },
         rec.target);
      if (item.live_game_thread && item.live_render_thread)
         item.matches = ValuesMatch(*item.live_game_thread, rec.target) && ValuesMatch(*item.live_render_thread, rec.target);
      results.push_back(std::move(item));
   }
   return results;
}
} // namespace Console
} // namespace UE
} // namespace Engine
} // namespace Luma
