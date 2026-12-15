#pragma once

#include <cstdint>

#include "Settings/Settings.hpp"

namespace Luma {
namespace Engine {
namespace UE3 {
namespace Resolution {
namespace Keys {
inline constexpr Settings::Id<Settings::EnumIndex> UE3_RENDER_SCALE = {"Luma.Engine.UE3.RenderScale"};
} // namespace Keys
} // namespace Resolution

// Init only, before Luma.toml loads. Registers the generic UE3 ScreenPercentage quality preset under Unreal Engine.
void EnableResolutionControls(int32_t default_quality_index = 0);

// Returns the target UE3 ScreenPercentage (100.f = Native).
float GetTargetScreenPercentage();
} // namespace UE3
} // namespace Engine
} // namespace Luma
