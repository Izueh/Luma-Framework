#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace Luma {
namespace Engine {
namespace UE {

enum class Source : uint8_t
{
   Unknown,
   FileVersionResource,
   ProductVersionResource,
   RuntimeAccessor,
   UE3Signature,
   BuildBranch,
   GameOverride,
   RuntimeGlobals,
};

struct Version
{
   uint32_t major = 0;
   uint32_t minor = 0;
   uint32_t patch = 0;

   uint32_t changelist = 0;
   Source source = Source::Unknown;

   constexpr bool IsValid() const { return major >= 3; }

   constexpr uint32_t Value() const { return major * 100 + minor; }

   constexpr bool IsUE3() const { return major == 3; }

   constexpr bool IsUE4() const { return major == 4; }

   constexpr bool IsUE5() const { return major == 5; }

   bool operator==(const Version&) const = default;
   auto operator<=>(const Version&) const = default;
   std::string ToString() const;
};

// Pure parser for engine branch strings (e.g. L"++UE4+Release-4.18", L"++UE5+Release-5.3.2").
Version ParseVersionString(std::wstring_view text);

// Loaded resources and data sections only, safe during process attach.
Version GetStaticVersion();
// Call after process attach. May invoke FEngineVersion::Current().
Version GetVersion();
} // namespace UE
} // namespace Engine
} // namespace Luma
