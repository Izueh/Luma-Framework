#pragma once

#include <algorithm>
#include <cstdint>

namespace Luma::Engine::UE3 {

inline uint32_t ScaleSize(uint32_t size, float screen_percentage)
{
   const float scale = std::clamp(screen_percentage * 0.01f, 0.f, 1.f);
   return uint32_t(std::max(1, int(float(size) * scale)));
}

inline uint32_t UnscaleSize(uint32_t size, float screen_percentage)
{
   const float scale = std::clamp(screen_percentage * 0.01f, 0.f, 1.f);
   return scale > 0.f ? uint32_t(float(size) * (1.f / scale)) : 0;
}

// Finds the view scaling percentage closest above "nominal_screen_percentage", and the matching unscaling percentage (HUD canvas),
// so that unscaling the truncated render size gives back exactly the output size on both axes (the engine truncates both ways).
// Aligns the render size to (width_alignment, height_alignment) so half-res and tiled compute passes
// have no partial edge tiles (e.g. 2x2 for half-res passes, 32x2 for 16x16 checkerboard tiled lighting).
// Fall back to native if no pair fits.
inline void FindScreenPercentages(uint32_t output_width, uint32_t output_height, float nominal_screen_percentage, float& screen_percentage, float& unscale_screen_percentage, uint32_t width_alignment = 2, uint32_t height_alignment = 2)
{
   screen_percentage = 100.f;
   unscale_screen_percentage = 100.f;
   if (!output_width || !output_height || !(nominal_screen_percentage > 0.f && nominal_screen_percentage < 100.f))
   {
      return;
   }
   for (int step = 0; step < 20000; step++)
   {
      const float candidate = nominal_screen_percentage + float(step) * 0.005f;
      if (candidate >= 100.f)
         break;
      const uint32_t render_width = ScaleSize(output_width, candidate);
      const uint32_t render_height = ScaleSize(output_height, candidate);
      if ((width_alignment > 1 && render_width % width_alignment != 0) || (height_alignment > 1 && render_height % height_alignment != 0))
      {
         continue;
      }
      // Valid unscaling scales are in (render / (output + 1), render / output] on each axis
      const double min_scale = std::max(double(render_width) / double(output_width + 1), double(render_height) / double(output_height + 1));
      const double max_scale = std::min(double(render_width) / double(output_width), double(render_height) / double(output_height));
      if (min_scale >= max_scale)
      {
         continue;
      }
      const float unscale_candidate = float((min_scale + max_scale) * 50.0);
      if (UnscaleSize(render_width, unscale_candidate) == output_width && UnscaleSize(render_height, unscale_candidate) == output_height)
      {
         screen_percentage = candidate;
         unscale_screen_percentage = unscale_candidate;
         return;
      }
   }
}
} // namespace Luma::Engine::UE3
