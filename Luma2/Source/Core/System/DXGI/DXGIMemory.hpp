#pragma once

#include <cstdint>
#include <optional>

// Local video memory budget of the primary GPU adapter (DXGI), for engine subsystems that size their streaming pools from VRAM.
namespace Luma {
namespace System {
namespace DXGI {
struct VideoMemoryInfo
{
   uint64_t dedicated_mb = 0;
   uint64_t budget_mb = 0; // OS-assigned local VRAM budget (falls back to dedicated_mb)
   uint64_t current_usage_mb = 0;
};

// Queries the first hardware DXGI adapter (or the one matching `luid` when non-zero). Any thread outside the loader lock.
std::optional<VideoMemoryInfo> QueryVideoMemory(uint64_t adapter_luid = 0);
} // namespace DXGI
} // namespace System
} // namespace Luma
