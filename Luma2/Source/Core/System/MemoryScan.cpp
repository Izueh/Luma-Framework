#include "System/MemoryScan.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace Luma {
namespace System {
namespace Memory {

std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const BytePattern> pattern, bool first_only, size_t step_size)
{
   std::vector<const std::byte*> matches;
   if (step_size == 0 || pattern.empty() || pattern.size() > memory.size())
      return matches;
   const size_t last = memory.size() - pattern.size();
   for (size_t i = 0;; i += step_size)
   {
      bool found = true;
      for (size_t j = 0; j < pattern.size() && found; j++)
         found = pattern[j].wildcard || memory[i + j] == pattern[j].value;
      if (found)
      {
         matches.push_back(memory.data() + i);
         if (first_only)
            break;
      }
      if (step_size > last - i)
         break;
   }
   return matches;
}

std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const std::byte> pattern, bool first_only, size_t step_size)
{
   std::vector<const std::byte*> matches;
   if (step_size == 0 || pattern.empty() || pattern.size() > memory.size())
      return matches;
   const size_t last = memory.size() - pattern.size();
   for (size_t i = 0;; i += step_size)
   {
      if (std::memcmp(memory.data() + i, pattern.data(), pattern.size()) == 0)
      {
         matches.push_back(memory.data() + i);
         if (first_only)
            break;
      }
      if (step_size > last - i)
         break;
   }
   return matches;
}

std::vector<std::byte*> ScanModuleForPattern(std::span<const BytePattern> pattern, HMODULE module, size_t step_size, bool executable)
{
   std::vector<std::byte*> matches;
   auto* base = reinterpret_cast<std::byte*>(module ? module : GetModuleHandleW(nullptr));
   const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || pattern.empty())
      return matches;
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
   if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC)
      return matches;
   const auto* section = IMAGE_FIRST_SECTION(nt);
   for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
   {
      const DWORD rva = section->VirtualAddress;
      if (((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) != executable || rva >= nt->OptionalHeader.SizeOfImage)
         continue;
      const size_t size = std::min(section->Misc.VirtualSize, nt->OptionalHeader.SizeOfImage - rva);
      if (!IsReadable(base + rva, size))
         continue;
      for (const auto* address : ScanForPattern({base + rva, size}, pattern, false, step_size))
         matches.push_back(const_cast<std::byte*>(address));
   }
   return matches;
}

bool PatchMemory(void* address, const void* source, size_t size)
{
   DWORD previous;
   if (!address || !source || !size || !VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &previous))
      return false;
   std::memcpy(address, source, size);
   DWORD unused;
   const bool restored = VirtualProtect(address, size, previous, &unused) != FALSE;
   return FlushInstructionCache(GetCurrentProcess(), address, size) && restored;
}

void* VirtualAllocNear(const void* target, size_t size, DWORD protection)
{
   if (!target || !size || size > INT32_MAX)
      return nullptr;
   SYSTEM_INFO info;
   GetSystemInfo(&info);
   const uint64_t origin = reinterpret_cast<uintptr_t>(target);
   const uint64_t step = info.dwAllocationGranularity;
   const uint64_t center = origin - origin % step;
   const uint64_t low = reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress);
   const uint64_t high = reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress);
   for (uint64_t delta = 0; delta <= uint64_t(INT32_MAX) + step; delta += step)
   {
      for (uint64_t address : {center + delta, center - delta})
      {
         if (address < low || address > high || address + size - 1 > high ||
            address + uint64_t(INT32_MAX) + 1 < origin || address + size - 1 > origin + INT32_MAX)
            continue;
         void* candidate = reinterpret_cast<void*>(uintptr_t(address));
         MEMORY_BASIC_INFORMATION region;
         if (VirtualQuery(candidate, &region, sizeof(region)) && region.State == MEM_FREE && region.RegionSize >= size)
            if (void* result = VirtualAlloc(candidate, size, MEM_RESERVE | MEM_COMMIT, protection))
               return result;
      }
   }
   return nullptr;
}

void* RedirectCall(std::byte* site, void* destination)
{
   if (!site || !destination || *site != std::byte{0xE8})
      return nullptr;
   int32_t old_offset;
   std::memcpy(&old_offset, site + 1, sizeof(old_offset));
   auto* next = site + 5;
#ifdef _WIN64
   auto* stub = static_cast<uint8_t*>(VirtualAllocNear(next, 14, PAGE_READWRITE));
   if (!stub)
      return nullptr;
   constexpr uint8_t jump[] = {0xFF, 0x25, 0, 0, 0, 0}; // jmp [rip+0]
   std::memcpy(stub, jump, sizeof(jump));
   std::memcpy(stub + sizeof(jump), &destination, sizeof(destination));
   const auto offset = int32_t(reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(next));
   DWORD old;
   if (!VirtualProtect(stub, 14, PAGE_EXECUTE_READ, &old) || !FlushInstructionCache(GetCurrentProcess(), stub, 14))
   {
      VirtualFree(stub, 0, MEM_RELEASE);
      return nullptr;
   }
   if (!PatchMemory(site + 1, &offset, sizeof(offset)))
   {
      if (PatchMemory(site + 1, &old_offset, sizeof(old_offset)))
         VirtualFree(stub, 0, MEM_RELEASE);
      return nullptr;
   }
   return next + old_offset;
#else
   // E8 is already in place. On x86 the displacement wraps over the entire address space.
   const auto offset = int32_t(reinterpret_cast<uintptr_t>(destination) - reinterpret_cast<uintptr_t>(next));
   if (!PatchMemory(site + 1, &offset, sizeof(offset)))
   {
      PatchMemory(site + 1, &old_offset, sizeof(old_offset));
      return nullptr;
   }
   return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(next) + old_offset);
#endif
}
} // namespace Memory
} // namespace System
} // namespace Luma
