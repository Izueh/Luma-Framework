#pragma once

#include "Engine/UE3/Camera.hpp"
#include "Engine/UE3/Jitter.hpp"
#include "Engine/UE3/ScreenPercentage.hpp"
#include "Engine/UE3/TemporalView.hpp"

namespace Luma::Engine::UE3 {

// Non-translated FSceneView matrices. Match the game-thread projection to its
// render-thread copy, including when the renderer is a frame behind.
struct PlayerCamera
{
   struct Sample
   {
      std::array<float, 16> projection{};
      Math::float2 jitter{};
      Math::uint2 size{};
      uintptr_t state = 0;
      uint64_t serial = 0;
   };

   std::array<Sample, 4> pending{};
   uint64_t serial = 0, consumed = 0;
   Math::uint2 output{}, target{}, last_size{};
   JitterState jitter;
   ViewHistory history;
   Matrix last_inverse = IDENTITY;
   uintptr_t last_state = 0;
   float last_fov_scale = 0;
   Math::float2 previous_pixels{};

   void Begin(Math::uint2 display, bool evaluated, float percentage)
   {
      float scale = 100.f, inverse = 100.f;
      if (evaluated)
         FindScreenPercentages(display.x, display.y, percentage, scale, inverse);
      if (display != output || !evaluated)
      {
         history.valid = false;
         jitter.phase_index = 0;
      }
      if (display != output)
         consumed = serial;
      output = display;
      target = {ScaleSize(display.x, scale), ScaleSize(display.y, scale)};
      jitter.Update(target, output, evaluated);
   }

   Sample& Prepare(const float* projection, uintptr_t state)
   {
      auto& sample = pending[++serial % pending.size()];
      sample = {.jitter = jitter.NextNdc(target), .size = target, .state = state, .serial = serial};
      std::copy_n(projection, 16, sample.projection.begin());
      ApplyProjectionJitter(sample.projection.data(), nullptr, sample.jitter);
      return sample;
   }

   bool Capture(const float* view, const float* projection, uintptr_t state, Math::uint2 size,
      ShaderMatrix& reprojection, Camera& camera, Math::float2& previous)
   {
      const Sample* found = nullptr;
      for (const auto& sample : pending)
         if (sample.serial > consumed && sample.state == state && sample.size == size &&
            (!found || sample.serial < found->serial) && std::equal(sample.projection.begin(), sample.projection.end(), projection))
            found = &sample;
      if (!found)
         return false;

      Matrix rotation{}, perspective{}, inverse;
      for (unsigned i = 0; i < 16; ++i)
      {
         if (!std::isfinite(view[i]) || !std::isfinite(projection[i]))
            return false;
         rotation[i / 4][i % 4] = view[i];
         perspective[i / 4][i % 4] = projection[i];
      }
      if (!Invert(rotation, inverse))
         return false;
      double distance_squared = 0, forward_dot = 0;
      for (unsigned i = 0; i < 3; ++i)
      {
         const double delta = inverse[3][i] - last_inverse[3][i];
         distance_squared += delta * delta;
         forward_dot += inverse[2][i] * last_inverse[2][i];
      }
      // Stateless UE3 builds don't expose a stable camera-cut flag. Reject
      // discontinuities over 10 m, 60 degrees or a sudden lens change.
      const bool cut = last_state != state || size != last_size || distance_squared > 1e6 ||
         forward_dot < 0.5 || std::abs(last_fov_scale - projection[5]) > 0.25f;
      const bool continuous = history.Advance({Multiply(rotation, perspective), {}}, found->serial, cut, reprojection);
      camera = BuildCamera(projection, found->jitter, size, !continuous);
      previous = continuous ? previous_pixels : camera.jitter_pixels;
      previous_pixels = camera.jitter_pixels;
      last_inverse = inverse;
      last_state = state;
      last_size = size;
      last_fov_scale = projection[5];
      consumed = found->serial;
      return true;
   }
};
} // namespace Luma::Engine::UE3
