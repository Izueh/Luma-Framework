#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Engine {
namespace UE {
namespace Resolution {
namespace Keys {
inline constexpr Settings::Id<Settings::EnumIndex> UE_DYNAMIC_RESOLUTION = {"Luma.Engine.Unreal.DynamicResolution"};

inline constexpr Settings::Id<float> UE_DRS_MIN_SCALE = {"Luma.Engine.Unreal.MinScale"};

inline constexpr Settings::Id<float> UE_DRS_MAX_SCALE = {"Luma.Engine.Unreal.MaxScale"};

inline constexpr Settings::Id<float> UE_MAX_FPS = {"Luma.Engine.Unreal.MaxFps"};
} // namespace Keys
} // namespace Resolution
} // namespace UE
} // namespace Engine
} // namespace Luma
