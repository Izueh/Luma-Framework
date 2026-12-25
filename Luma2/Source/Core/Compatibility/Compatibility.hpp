#pragma once

#include <cstdint>
#include <optional>

namespace Luma {
namespace Compatibility {

struct SrOptions
{
   std::optional<bool> force_hdr;
   std::optional<bool> force_auto_exposure;
   std::optional<float> force_pre_exposure;
   std::optional<uint32_t> force_render_preset; // DLSS render preset hint (ignored by non-DLSS libraries)
};

struct FgOptions
{
   bool encode_hudless = true;
};

struct Options
{
   SrOptions sr;
   FgOptions fg;
   // Luma's mirrors stand in for the game's resources it passes to its SR and FG while Luma is enabled
   bool mirror_resources = true;
};
} // namespace Compatibility
} // namespace Luma
