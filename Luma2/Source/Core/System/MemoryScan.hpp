#pragma once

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
std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const BytePattern> pattern, bool first_only = false);
std::vector<const std::byte*> ScanForPattern(std::span<const std::byte> memory, std::span<const std::byte> pattern, bool first_only = false);
} // namespace Memory
} // namespace System
} // namespace Luma
