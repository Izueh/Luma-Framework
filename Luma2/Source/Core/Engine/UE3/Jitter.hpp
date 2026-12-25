#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "Common/Math.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma::Engine::UE3 {

inline uint32_t ComputeJitterPhases(Math::uint2 render_size, Math::uint2 output_size)
{
   const uint32_t base_phases = uint32_t(Effects::SR::GetDefaultJitterPhases());
   if (!render_size.y || !output_size.y)
      return base_phases;
   const float ratio = std::max(float(output_size.y) / float(render_size.y), 1.f);
   return uint32_t(std::max(float(base_phases), std::ceil(float(base_phases) * ratio * ratio)));
}

inline Math::float2 JitterNdc(uint32_t index, Math::uint2 size)
{
   if (!size.x || !size.y)
      return {};
   return {Effects::SR::HaltonSequence(index, 2) * 2.f / float(size.x),
      Effects::SR::HaltonSequence(index, 3) * -2.f / float(size.y)};
}

inline void ApplyJitter(float* projection, Math::float2 offset)
{
   if (projection && projection[11] == 1.f)
   {
      projection[8] += offset.x;
      projection[9] += offset.y;
   }
}

inline void ApplyProjectionJitter(float* projection, float* secondary_projection, Math::float2 offset)
{
   ApplyJitter(projection, offset);
   ApplyJitter(secondary_projection, offset);
}

struct JitterState
{
   uint32_t phase_index = 0;
   uint32_t phase_count = uint32_t(Effects::SR::GetDefaultJitterPhases());
   bool enabled = false;

   void Update(Math::uint2 render_size, Math::uint2 output_size, bool enable)
   {
      enabled = enable;
      phase_count = ComputeJitterPhases(render_size, output_size);
   }

   Math::float2 NextNdc(Math::uint2 render_size)
   {
      if (!enabled || !phase_count)
         return {};
      return JitterNdc(phase_index++ % phase_count, render_size);
   }
};
} // namespace Luma::Engine::UE3
