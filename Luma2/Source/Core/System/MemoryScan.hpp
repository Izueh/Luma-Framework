#pragma once

#include <Windows.h>
#include <cstddef>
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

// Any thread.
std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const BytePattern> pattern, bool first_only = false, size_t step_size = 1);
std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const std::byte> pattern, bool first_only = false, size_t step_size = 1);
// Loaded PE images of the current architecture. Null selects the main executable.
std::vector<std::byte*> ScanModuleForPattern(std::span<const BytePattern> pattern, HMODULE module = nullptr, size_t step_size = 1);
bool PatchMemory(void* address, const void* source, size_t size);
void* VirtualAllocNear(const void* target, size_t size, DWORD protection = PAGE_EXECUTE_READWRITE);
// Installation only, while the call site is idle. The x64 stub lives for the process lifetime.
void* RedirectCall(std::byte* site, void* destination);
} // namespace Memory
} // namespace System
} // namespace Luma
