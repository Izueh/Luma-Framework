#pragma once
#include "Luma.hpp"
#include "Resources/D3D11/D3D11CBufferReadback.hpp"
#include <cmath>
#include <cstring>

namespace Luma::Game {

// Only the leading registers of PS b0 are needed on the CPU. The motion
// decoder binds the complete game buffer, including its reprojection matrix.
struct TemporalAA
{
   Math::float4 screen;
   Math::float4 frame_bits;
   Math::float4 jitter;
};

struct Temporal
{
   Resources::CBufferReadback::D3D11::ShadowCache buffers;
   Camera camera;
   Math::uint2 viewport{};
   Math::float2 jitter_uv{};
   bool reset = true;
   bool scaling = false;
   bool tonemapped = false;

   // IView_Combined_cbView is 768 bytes. Reject shadow cameras and UI
   // projections before using the first jittered full scene view.
   void ReadView(const void* bytes)
   {
      struct View
      {
         float projection[16];
         float view_matrices[48];
         float inverse[16];
         int origin[2];
         int size[2];
      } v;

      static_assert(offsetof(View, size) == 328);
      std::memcpy(&v, bytes, sizeof(v));
      const auto* p = v.projection;
      if (v.size[0] <= 0 || v.size[1] <= 0 || p[5] <= 0 || p[10] >= -1 || p[14] >= 0 || (p[8] == 0 && p[9] == 0)) return;
      for (int i = 0; i < 4; i++)
         for (int j = 0; j < 4; j++)
         {
            float sum = 0;
            for (int k = 0; k < 4; k++)
               sum += p[i * 4 + k] * v.inverse[k * 4 + j];
            if (!(std::abs(sum - float(i == j)) < 0.01f)) return;
         }
      // Right handed projection: m11 = cot(fov/2), A = f/(n-f), B = n*f/(n-f).
      camera.vert_fov = 2.f * std::atan(1.f / p[5]);
      camera.near_plane = p[14] / p[10];
      camera.far_plane = p[14] / (1.f + p[10]);
      viewport = {UINT(v.size[0]), UINT(v.size[1])};
   }
};
} // namespace Luma::Game
