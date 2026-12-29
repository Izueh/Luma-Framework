#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Effects {
namespace SR {
namespace Keys {

inline constexpr Settings::Id<int32_t> SR_PROVIDER = {"Luma.SuperResolution.Provider"};

inline constexpr Settings::Id<int32_t> SR_DLSS_PRESET = {"Luma.SuperResolution.DlssPreset"};

inline constexpr Settings::Id<int32_t> SR_FSR4_MODEL = {"Luma.SuperResolution.Fsr4Model"};

inline constexpr Settings::Id<float> SR_VELOCITY_FACTOR = {"Luma.SuperResolution.FsrVelocityFactor"};

inline constexpr Settings::Id<int32_t> SR_AUTO_EXPOSURE = {"Luma.SuperResolution.AutoExposure"};

inline constexpr Settings::Id<bool> SR_USE_REACTIVE_MASK = {"Luma.SuperResolution.UseReactiveMask"};

inline constexpr Settings::Id<bool> SR_DEBUG_VIEW = {"Development.SuperResolution.DebugView"};

inline constexpr Settings::Id<float> SR_PRE_EXPOSURE = {"Development.SuperResolution.PreExposure"};
} // namespace Keys
} // namespace SR
} // namespace Effects
} // namespace Luma
