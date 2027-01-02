#pragma once

#include <cfloat>
#include <cmath>

#include "Common/Math.hpp"
#include "DeviceData/DeviceData.hpp"

namespace Luma::Engine::UE3 {

// Builds Luma::Camera from a UE3 row-vector perspective projection matrix (1 unit = 1 cm).
inline Camera BuildCamera(const float* projection, Math::float2 jitter_ndc, Math::uint2 render_size, bool camera_cut, bool inverted_depth = false)
{
   Camera camera = {};
   camera.camera_cut = camera_cut;
   camera.jitter_pixels = {jitter_ndc.x * float(render_size.x) * 0.5f, jitter_ndc.y * float(render_size.y) * -0.5f};
   if (!projection)
      return camera;

   const float y_scale = std::abs(projection[5]);
   if (y_scale > 1e-4f)
      camera.vert_fov = 2.f * std::atan2(1.f, y_scale);

   const float m22 = projection[10];
   const float m32 = projection[14];
   const float near_cm = inverted_depth
      ? (std::abs(1.f - m22) > 1e-6f ? (m32 / (1.f - m22)) : 1.f)
      : (std::abs(m22) > 1e-6f ? (-m32 / m22) : 1.f);
   const float far_cm = inverted_depth
      ? (std::abs(m22) > 1e-6f ? (-m32 / m22) : FLT_MAX)
      : (std::abs(1.f - m22) > 1e-6f ? (m32 / (1.f - m22)) : FLT_MAX);

   float near_m = near_cm / 100.f;
   if (!std::isfinite(near_m) || near_m < 0.01f || near_m > 100.f)
      near_m = 0.01f;
   float far_m = (far_cm == FLT_MAX) ? FLT_MAX : (far_cm / 100.f);
   if (!std::isfinite(far_m) || far_m <= near_m)
      far_m = FLT_MAX;

   camera.near_plane = near_m;
   camera.far_plane = far_m;
   return camera;
}
} // namespace Luma::Engine::UE3
