#pragma once

#include <cstdint>

namespace Luma {

// Shared with Hooks, which cannot depend on Shaders.
enum class ShaderStage : uint8_t
{
   Vertex,
   Hull,
   Domain,
   Geometry,
   Pixel,
   Compute,
   Amplification,
   Mesh,
};
} // namespace Luma
