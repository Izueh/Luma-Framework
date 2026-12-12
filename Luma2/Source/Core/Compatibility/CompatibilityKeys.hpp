#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Compatibility {
namespace Keys {
// Game-shipped SR and FG compatibility
inline constexpr Settings::Id<bool> COMPATIBILITY_MIRROR_RESOURCES = {"Luma.Compatibility.MirrorResources"};

inline constexpr Settings::Id<Settings::EnumIndex> COMPATIBILITY_FORCE_HDR = {"Luma.Compatibility.ForceHdr"};
} // namespace Keys
} // namespace Compatibility
} // namespace Luma
