#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Engine {
namespace UE {
namespace Resolution {
namespace Keys {

inline constexpr Settings::Id<int32_t> UE_DYNAMIC_RESOLUTION = {"Luma.Engine.Unreal.Resolution.DynamicResolution"};

inline constexpr Settings::Id<float> UE_DRS_MIN_SCALE = {"Luma.Engine.Unreal.Resolution.MinScale"};

inline constexpr Settings::Id<float> UE_DRS_MAX_SCALE = {"Luma.Engine.Unreal.Resolution.MaxScale"};

inline constexpr Settings::Id<float> UE_MAX_FPS = {"Luma.Engine.Unreal.Resolution.MaxFps"};

inline constexpr Settings::Id<bool> UE_FORCE_SCREEN_PERCENTAGE_100 = {"Luma.Engine.Unreal.Resolution.ForceScreenPercentage100"};

inline constexpr Settings::Id<float> UE_SCREEN_PERCENTAGE = {"Luma.Engine.Unreal.Resolution.ScreenPercentage"};

inline constexpr Settings::Id<bool> UE_DISABLE_MOTION_BLUR_EARLY_SCALING = {"Luma.Engine.Unreal.Resolution.DisableMotionBlurEarlyScaling"};
} // namespace Keys
} // namespace Resolution
} // namespace UE
} // namespace Engine
} // namespace Luma
