#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace Keys {
inline constexpr Settings::Id<Settings::EnumIndex> FG_PROVIDER = {"Luma.FrameGeneration.Provider"};

inline constexpr Settings::Id<Settings::EnumIndex> FG_MULTIPLIER = {"Luma.FrameGeneration.Multiplier"};

inline constexpr Settings::Id<Settings::EnumIndex> FG_LOW_LATENCY = {"Luma.FrameGeneration.LowLatency"};

// Each FG backend has its own debug views
inline constexpr Settings::Id<Settings::EnumIndex> FG_XESS_FG_DEBUG_VIEW = {"Development.FrameGeneration.XeSS.DebugView"};

inline constexpr Settings::Id<Settings::EnumIndex> FG_DLSS_G_DEBUG_VIEW = {"Development.FrameGeneration.DLSS.DebugView"};

inline constexpr Settings::Id<Settings::EnumIndex> FG_FSR_FG_DEBUG_VIEW = {"Development.FrameGeneration.FSR.DebugView"};
} // namespace Keys
} // namespace FG
} // namespace Effects
} // namespace Luma
