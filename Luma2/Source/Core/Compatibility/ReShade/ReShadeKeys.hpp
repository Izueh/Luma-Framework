#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Compatibility {
namespace ReShade {
namespace Keys {

// Test builds: "ReShade64.dll" next to Luma is loaded, from the game's next start
inline constexpr Settings::Id<bool> LOAD_RESHADE = {"Luma.Compatibility.ReShade.Load"};

// Test builds: Luma registers as a ReShade add-on, so its present work runs before ReShade's effects, from the game's next start
inline constexpr Settings::Id<bool> RESHADE_BRIDGE = {"Luma.Compatibility.ReShade.Bridge"};
} // namespace Keys
} // namespace ReShade
} // namespace Compatibility
} // namespace Luma
