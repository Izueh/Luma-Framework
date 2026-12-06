#pragma once

#include "camera_capture.h"

// The tonemap's constants ("0x2C028EF1"'s b0) for its second draw at the output size: read from where the game uploaded them, with the
// pixel sized ones rescaled. A read that misses (seen once while driving, unexplained) takes the last good ones, for a few frames in a row,
// rather than dropping to the game's own upscale.
class TonemapConstants
{
public:
   // False if there are none for this frame
   bool Read(ID3D11DeviceContext* context, CameraCapture& capture, RenderSize render_size, RenderSize output_size, float (&rows)[16][4]);

private:
   // Frames in a row: more misses than that mean another layout (the check failed), not a missed read
   static constexpr uint32_t kMaxReuses = 8;

   static CameraCapture::Binding GetBinding(ID3D11DeviceContext* context);
   static bool Rescale(float (&rows)[16][4], RenderSize render_size, RenderSize output_size);
   bool CanReuse(RenderSize render_size, RenderSize output_size) const;

   float last_rows[16][4] = {}; // Rescaled
   RenderSize last_render_size = {};
   RenderSize last_output_size = {};
   uint32_t misses = 0; // In a row
   bool logged = false;
};

inline bool TonemapConstants::Read(ID3D11DeviceContext* context, CameraCapture& capture, RenderSize render_size, RenderSize output_size, float (&rows)[16][4])
{
   const CameraCapture::Binding binding = GetBinding(context);
   const bool read = binding.buffer && capture.ReadMapped(binding, rows, sizeof(rows));
   if (read && Rescale(rows, render_size, output_size))
   {
      std::memcpy(last_rows, rows, sizeof(rows));
      last_render_size = render_size;
      last_output_size = output_size;
      misses = 0;
      return true;
   }
   misses++;
   if (CanReuse(render_size, output_size))
   {
      std::memcpy(rows, last_rows, sizeof(rows));
      return true;
   }
   if (logged)
      return false;
   logged = true;
   if (!read)
      Luma::Utils::Log::Warning("Heat: the tonemap's constants couldn't be read at {} x {}, so this scene gets the game's own upscale", render_size.width, render_size.height);
   else
      Luma::Utils::Log::Warning("Heat: the tonemap's constants aren't the expected ones at {} x {} (c1.w {}, c6 {} {}), so this scene gets the game's own upscale", render_size.width, render_size.height, rows[1][3], rows[6][0], rows[6][1]);
   return false;
}

// The pixel shader's b0 as the game bound it: a 16 row window of a big dynamic buffer (D3D11.1). No buffer if it isn't that.
inline CameraCapture::Binding TonemapConstants::GetBinding(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11DeviceContext1> context1;
   if (FAILED(context->QueryInterface(context1.put())))
      return {};
   ComPtr<ID3D11Buffer> buffer;
   UINT first_constant = 0;
   UINT constant_count = 0;
   context1->PSGetConstantBuffers1(0, 1, buffer.put(), &first_constant, &constant_count);
   if (constant_count < 16)
      return {};
   // Only the pointer is kept, for the map lookup: the buffer stays alive while it's bound
   return {.buffer = buffer.get(), .offset = uint64_t(first_constant) * CameraCapture::kConstantSize};
}

// The pixel sized constants (measured at 33 to 200%): c1.w = width / 8 rounded down (a lens blur's size in pixels; 0 in menus, as in the
// main menu), and c6.xy the grain texture's tiling: ±width / 512 and ±height / 512 in game, both 0.6 times that or both 0 on the 3D
// loading screens (both signs flip at random from frame to frame). They're checked against the render size first: anything else means
// another layout, so no redraw.
inline bool TonemapConstants::Rescale(float (&rows)[16][4], RenderSize render_size, RenderSize output_size)
{
   const float render_width = float(render_size.width);
   const float render_height = float(render_size.height);
   auto matches = [](float value, float expected)
   { return std::abs(value - expected) <= std::abs(expected) * 1e-3f; };
   const bool blur_off = rows[1][3] == 0.f;
   if (!blur_off && !matches(rows[1][3], std::floor(render_width / 8.f)))
      return false;
   // The grain's tiling has the render size's aspect
   if (!matches(std::abs(rows[6][0]) * render_height, std::abs(rows[6][1]) * render_width))
      return false;
   if (!blur_off)
      rows[1][3] = std::floor(float(output_size.width) / 8.f);
   rows[6][0] *= float(output_size.width) / render_width;
   rows[6][1] *= float(output_size.height) / render_height;
   return true;
}

// The last good ones are a frame or a few old: only the grain's random flip and the exposure lag behind
inline bool TonemapConstants::CanReuse(RenderSize render_size, RenderSize output_size) const
{
   return misses <= kMaxReuses && render_size == last_render_size && output_size == last_output_size;
}
