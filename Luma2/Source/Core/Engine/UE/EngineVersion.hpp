#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace Luma {
namespace Engine {
namespace UE {
struct Version
{
   uint32_t major = 0;
   uint32_t minor = 0;
   uint32_t patch = 0;

   bool IsValid() const { return major >= 4; }

   bool operator==(const Version&) const = default;
   auto operator<=>(const Version&) const = default;
   std::string ToString() const;
};

// Pure parser for engine branch strings (e.g. L"++UE4+Release-4.18", L"++UE5+Release-5.3.2").
Version ParseVersionString(std::wstring_view text);

// Cached after the first call; falls back from the embedded branch string to PE FileVersion.
Version GetVersion();
} // namespace UE
} // namespace Engine
} // namespace Luma
