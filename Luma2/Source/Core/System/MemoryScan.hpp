#pragma once

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

namespace Luma {
namespace System {
namespace Memory {

struct BytePattern
{
   std::byte value{};
   bool wildcard = false;

   constexpr BytePattern(std::byte value_) : value(value_) {}

   constexpr BytePattern(unsigned int value_) : value(std::byte(value_)) {}

   enum class WildcardType
   {
      Wildcard,
   };

   constexpr explicit BytePattern(WildcardType) : wildcard(true) {}
};

inline constexpr BytePattern ANY{BytePattern::WildcardType::Wildcard};

struct Image
{
   const uint8_t* base = nullptr;
   size_t size = 0;

   bool Contains(const void* address, size_t length) const;
   const uint8_t* ResolveCall(const uint8_t* call) const;
};

inline bool IsReadable(const void* address, size_t size)
{
   uintptr_t begin = reinterpret_cast<uintptr_t>(address);
   if (begin == 0 || size == 0 || size > (std::numeric_limits<uintptr_t>::max)() - begin)
      return false;
   const uintptr_t end = begin + size;
   while (begin < end)
   {
      MEMORY_BASIC_INFORMATION region{};
      if (!VirtualQuery(reinterpret_cast<const void*>(begin), &region, sizeof(region)) || region.State != MEM_COMMIT ||
         (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
         return false;
      const DWORD access = region.Protect & 0xFF;
      if (access != PAGE_READONLY && access != PAGE_READWRITE && access != PAGE_WRITECOPY &&
         access != PAGE_EXECUTE_READ && access != PAGE_EXECUTE_READWRITE && access != PAGE_EXECUTE_WRITECOPY)
         return false;
      const uintptr_t region_end = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
      if (region_end <= begin)
         return false;
      begin = (std::min)(end, region_end);
   }
   return true;
}

inline bool IsExecutable(const void* address)
{
   MEMORY_BASIC_INFORMATION region{};
   if (!VirtualQuery(address, &region, sizeof(region)) || region.State != MEM_COMMIT ||
      (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
      return false;
   const DWORD access = region.Protect & 0xFF;
   return access == PAGE_EXECUTE_READ || access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
}

inline bool IsWritable(const void* address, size_t size = sizeof(void*))
{
   uintptr_t begin = reinterpret_cast<uintptr_t>(address);
   if (begin == 0 || size == 0 || size > (std::numeric_limits<uintptr_t>::max)() - begin)
      return false;
   const uintptr_t end = begin + size;
   while (begin < end)
   {
      MEMORY_BASIC_INFORMATION region{};
      if (!VirtualQuery(reinterpret_cast<const void*>(begin), &region, sizeof(region)) || region.State != MEM_COMMIT ||
         (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
         return false;
      const DWORD access = region.Protect & 0xFF;
      if (access != PAGE_READWRITE && access != PAGE_WRITECOPY)
         return false;
      const uintptr_t region_end = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
      if (region_end <= begin)
         return false;
      begin = (std::min)(end, region_end);
   }
   return true;
}

inline bool IsModuleData(const void* address)
{
   MEMORY_BASIC_INFORMATION region{};
   if (!VirtualQuery(address, &region, sizeof(region)) || region.State != MEM_COMMIT || region.Type != MEM_IMAGE)
      return false;
   const DWORD access = region.Protect & 0xFF;
   return (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0 && (access == PAGE_READWRITE || access == PAGE_WRITECOPY);
}

// Follows bounded relative jump thunks (e.g. incremental linking stubs), returning null if unreadable or non-executable.
inline const uint8_t* ResolveJumpThunk(const void* function)
{
   const auto* code = static_cast<const uint8_t*>(function);
   for (int i = 0; i < 4; ++i)
   {
      if (!code || !IsExecutable(code) || !IsReadable(code, 5))
         return nullptr;
      if (code[0] != 0xE9)
         return code;
      int32_t displacement = 0;
      std::memcpy(&displacement, code + 1, sizeof(displacement));
      code += 5 + displacement;
   }
   return nullptr;
}

inline bool Image::Contains(const void* address, size_t length) const
{
   const uintptr_t first = reinterpret_cast<uintptr_t>(base);
   const uintptr_t pointer = reinterpret_cast<uintptr_t>(address);
   return pointer >= first && pointer - first <= size && length <= size - (pointer - first);
}

inline const uint8_t* Image::ResolveCall(const uint8_t* call) const
{
   if (!Contains(call, 5) || !IsReadable(call, 5) || call[0] != 0xE8)
      return nullptr;
   int32_t displacement = 0;
   std::memcpy(&displacement, call + 1, sizeof(displacement));
   const auto* target = ResolveJumpThunk(call + 5 + displacement);
   return target && Contains(target, 5) ? target : nullptr;
}

template <size_t N>
inline bool Matches(const uint8_t* bytes, size_t size, const std::array<int, N>& pattern)
{
   if (size < N)
      return false;
   for (size_t i = 0; i < N; ++i)
      if (pattern[i] >= 0 && bytes[i] != pattern[i])
         return false;
   return true;
}

// Any thread.
std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const BytePattern> pattern, bool first_only = false, size_t step_size = 1);
std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const std::byte> pattern, bool first_only = false, size_t step_size = 1);
// Loaded PE images of the current architecture. Null selects the main executable.
std::vector<std::byte*> ScanModuleForPattern(std::span<const BytePattern> pattern, HMODULE module = nullptr, size_t step_size = 1, bool executable = true);
bool PatchMemory(void* address, const void* source, size_t size);
void* VirtualAllocNear(const void* target, size_t size, DWORD protection = PAGE_EXECUTE_READWRITE);
// Installation only, while the call site is idle. The x64 stub lives for the process lifetime.
void* RedirectCall(std::byte* site, void* destination);
} // namespace Memory
} // namespace System
} // namespace Luma
