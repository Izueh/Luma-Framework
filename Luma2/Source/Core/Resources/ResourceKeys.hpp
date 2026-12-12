#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Resources {
namespace Keys {
inline constexpr Settings::Id<bool> RESOURCE_POOL = {"Luma.Resources.Pool"};

// Luma's mirrors of the game's textures swapped in (Resources::Mirrors), Development
inline constexpr Settings::Id<bool> UPGRADES = {"Luma.Resources.Upgrades"};

// Chain propagation mode for indirect texture upgrades (Resources::Chains), Development
inline constexpr Settings::Id<Settings::EnumIndex> CHAINS = {"Luma.Resources.Chains"};

// Resolution scaling of mirrors and viewports (Resources::Scaling), Development
inline constexpr Settings::Id<bool> SCALING = {"Luma.Resources.Scaling"};

// Luma's mirrors of the game's samplers swapped in (Resources::Samplers), Development
inline constexpr Settings::Id<bool> SAMPLERS = {"Luma.Resources.Samplers"};

// Development builds: replaces the sampler LOD bias offset (0 until SR sets one)
inline constexpr Settings::Id<bool> SAMPLERS_CUSTOM_BIAS = {"Development.Samplers.CustomBias"};

inline constexpr Settings::Id<float> SAMPLERS_BIAS = {"Development.Samplers.Bias"};

// Development builds: DevSetting01 to 10 of LumaSettings
inline constexpr std::array<Settings::Id<float>, 10> DEV_SETTINGS = {{
   {"Development.Setting01"},
   {"Development.Setting02"},
   {"Development.Setting03"},
   {"Development.Setting04"},
   {"Development.Setting05"},
   {"Development.Setting06"},
   {"Development.Setting07"},
   {"Development.Setting08"},
   {"Development.Setting09"},
   {"Development.Setting10"},
}};
} // namespace Keys
} // namespace Resources
} // namespace Luma
