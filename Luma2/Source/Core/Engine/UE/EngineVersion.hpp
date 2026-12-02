#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// Generic Unreal Engine 4 / 5 version detection: scans the game executable's read-only data for the embedded engine branch string
// (e.g. L"++UE4+Release-4.18", L"++UE5+Release-5.1"), falling back to the PE FileVersion resource. Cached after first call.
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

// Detects and caches the running Unreal Engine version of the host executable.
Version GetVersion();
} // namespace UE
} // namespace Engine
} // namespace Luma
