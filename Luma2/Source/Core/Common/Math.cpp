#include "Common/Math.hpp"

#include <array>
#include <cmath>
#include <limits>

namespace Luma {
namespace Math {

uint2 FindClosestIntegerResolutionForAspectRatio(double width, double height, double aspect_ratio)
{
   // Rounding both sides the same way can move the aspect ratio further from the target, so try the floor/ceil combinations and keep the closest.
   const uint32_t ceiled_width = uint32_t(std::ceil(width));
   const uint32_t ceiled_height = uint32_t(std::ceil(height));
   const uint32_t floored_width = uint32_t(std::floor(width));
   const uint32_t floored_height = uint32_t(std::floor(height));

   uint2 result = {floored_width, floored_height};
   double min_aspect_ratio_distance = (std::numeric_limits<double>::max)();
   for (const uint32_t new_width : std::array{ceiled_width, floored_width})
   {
      for (const uint32_t new_height : std::array{ceiled_height, floored_height})
      {
         const double new_aspect_ratio = double(new_width) / new_height;
         const double aspect_ratio_distance = std::abs((new_aspect_ratio / aspect_ratio) - 1.0);
         if (aspect_ratio_distance < min_aspect_ratio_distance)
         {
            min_aspect_ratio_distance = aspect_ratio_distance;
            result = {new_width, new_height};
         }
      }
   }
   return result;
}
} // namespace Math
} // namespace Luma
