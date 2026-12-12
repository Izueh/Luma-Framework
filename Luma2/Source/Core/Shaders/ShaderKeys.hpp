#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Shaders {
namespace Keys {
inline constexpr Settings::Id<bool> AUTO_COMPILE = {"Luma.Shaders.AutoCompile"};

// Development and Test builds: writes the game's shaders to Luma/Shaders/Dump
inline constexpr Settings::Id<bool> DUMP_SHADERS = {"Development.Shaders.Dump"};
} // namespace Keys
} // namespace Shaders
} // namespace Luma
