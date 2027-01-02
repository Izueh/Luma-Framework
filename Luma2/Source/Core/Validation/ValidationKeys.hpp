#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Validation {
namespace Keys {

// Development builds: D3D11/D3D12 debug layer, from the game's next start
inline constexpr Settings::Id<bool> DEBUG_LAYER = {"Development.Validation.DebugLayer"};

// Development builds: D3D12's debug layer with GPU-based validation, from the game's next start
inline constexpr Settings::Id<bool> GPU_VALIDATION = {"Development.Validation.GpuValidation"};

// Development builds: D3D12's Device Removed Extended Data (breadcrumbs, page faults), logged when the device is lost, from the next start
inline constexpr Settings::Id<bool> DRED = {"Development.Validation.Dred"};
} // namespace Keys
} // namespace Validation
} // namespace Luma
