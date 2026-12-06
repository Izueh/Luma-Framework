#pragma once

#include <bit>

#include "camera.h"
#include "camera_capture.h"

// The game's TAA resolve compute shaders: in game, in the start screen's garage and the menus, in the garage, and on the 3D loading
// screens. Bindings: t0 depth, t1 motion vectors, t3 color, t4 last frame's history, u2 the resolved color (what everything after reads),
// u3 this frame's history (next frame's t4), CB0 its constants (the same 25 rows in all four).
constexpr uint32_t kTaaInGameHash = 0xB90793E7;
constexpr uint32_t kTaaMenusHash = 0x5BA245F1;
// The garage's also filters what looks like the depth of field's blur size (t5 and t6 into u4 and u5), which SR doesn't write
constexpr uint32_t kTaaGarageHash = 0x71DA23A5;
// The 3D loading screens': the garage's, plus an offset in its reprojection (t2) and an encoded velocity (u0)
constexpr uint32_t kTaaLoadingHash = 0xB20F3CE7;

inline bool IsTaaResolve(const ShaderHashesList<OneShaderPerPipeline>& hashes)
{
   return hashes.Contains(kTaaInGameHash, ShaderStages::Compute) || hashes.Contains(kTaaMenusHash, ShaderStages::Compute) || hashes.Contains(kTaaGarageHash, ShaderStages::Compute) ||
          hashes.Contains(kTaaLoadingHash, ShaderStages::Compute);
}

// Whether the resolve writes more than SR replaces: then the game's runs first, and SR overwrites its color and history
inline bool HasOtherTaaOutputs(const ShaderHashesList<OneShaderPerPipeline>& hashes)
{
   return hashes.Contains(kTaaGarageHash, ShaderStages::Compute) || hashes.Contains(kTaaLoadingHash, ShaderStages::Compute);
}

// The resolve's resources SR uses, as bound for its dispatch
struct ResolveResources
{
   ComPtr<ID3D11Resource> depth;   // t0
   ComPtr<ID3D11Resource> mvs;     // t1
   ComPtr<ID3D11Resource> color;   // t3
   ComPtr<ID3D11Resource> output;  // u2
   ComPtr<ID3D11Resource> history; // u3
};

// The TAA's constant rows SR uses, read from the game's memory. The game fills them for this frame's view, so SR gets the same jitter,
// planes and FOV as the game's TAA. Rows 11-14 hold the inverse view projection without the jitter and rows 15-18 with it (column vectors,
// world = M * (x, y, z, 1) in NDC). Its w row is (0, 0, 1 / near - 1 / far, 1 / far), so w = 1 / view depth: 1 / far at z = 0 and
// 1 / near at z = 1 (reverse-Z).
struct TaaConstants
{
   float rows[25][4];

   // Row 0: width and height as uint, then their reciprocals
   RenderSize GetSize() const
   {
      return {std::bit_cast<uint32_t>(rows[0][0]), std::bit_cast<uint32_t>(rows[0][1])};
   }

   // Whether rows 11-14 look like the inverse view projection described above
   bool HasView() const
   {
      return rows[14][0] == 0.f && rows[14][1] == 0.f && rows[14][2] > 0.f && rows[14][3] >= 0.f;
   }

   Jitter GetJitter(RenderSize render_size) const;

   // 1 / w at z = 1
   float GetNearPlane() const
   {
      return 1.f / (rows[14][2] + rows[14][3]);
   }

   // Each camera has its own
   float GetFarPlane() const
   {
      constexpr float kInfiniteFar = 100000.f; // A stand-in if a view ever has no far plane
      if (rows[14][3] <= 0.f)
         return kInfiniteFar;
      return 1.f / rows[14][3];
   }

   // In radians. Column 1 is the camera's up axis times tan(fov / 2) (w = 1 / depth). Heat widens it with speed, so it changes every frame.
   float GetVerticalFov() const
   {
      const float up_length = std::sqrt(rows[11][1] * rows[11][1] + rows[12][1] * rows[12][1] + rows[13][1] * rows[13][1]);
      return 2.f * std::atan(up_length);
   }

   // In seconds
   float GetFrameTime() const
   {
      return rows[22][2];
   }

   // This frame's exposure over the last one's, which the TAA multiplies its history by
   float GetExposureRatio() const
   {
      return rows[24][0];
   }
};
static_assert(std::is_trivially_copyable_v<TaaConstants> && sizeof(TaaConstants) == 25 * 4 * sizeof(float));

// The jitter shifts NDC by (jx, jy), so the jittered inverse is the plain one times the inverse shift, and only column 3 differs: by
// column 0 * jx + column 1 * jy. Solved by least squares over the x, y and z rows, then in pixels, y down (SR's convention).
inline Jitter TaaConstants::GetJitter(RenderSize render_size) const
{
   const float right[3] = {rows[11][0], rows[12][0], rows[13][0]};
   const float up[3] = {rows[11][1], rows[12][1], rows[13][1]};
   const float shift[3] = {rows[11][3] - rows[15][3], rows[12][3] - rows[16][3], rows[13][3] - rows[17][3]};
   auto dot = [](const float (&a)[3], const float (&b)[3])
   { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };

   const float right_right = dot(right, right);
   const float up_up = dot(up, up);
   const float right_up = dot(right, up);
   const float determinant = right_right * up_up - right_up * right_up;
   if (determinant <= 0.f)
      return {0.f, 0.f};
   const float right_shift = dot(right, shift);
   const float up_shift = dot(up, shift);
   const float ndc_x = (up_up * right_shift - right_up * up_shift) / determinant;
   const float ndc_y = (right_right * up_shift - right_up * right_shift) / determinant;
   return {ndc_x * 0.5f * float(render_size.width), -ndc_y * 0.5f * float(render_size.height)};
}

// The resource behind a view, null for no view
inline ComPtr<ID3D11Resource> GetViewResource(ID3D11View* view)
{
   ComPtr<ID3D11Resource> resource;
   if (view)
      view->GetResource(resource.put());
   return resource;
}

// Read at the resolve's dispatch
inline ResolveResources GetResolveResources(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11ShaderResourceView> inputs[4];
   context->CSGetShaderResources(0, 4, PutArray(inputs));
   ComPtr<ID3D11UnorderedAccessView> outputs[4];
   context->CSGetUnorderedAccessViews(0, 4, PutArray(outputs));
   ResolveResources resources;
   resources.depth = GetViewResource(inputs[0].get());
   resources.mvs = GetViewResource(inputs[1].get());
   resources.color = GetViewResource(inputs[3].get());
   resources.output = GetViewResource(outputs[2].get());
   resources.history = GetViewResource(outputs[3].get());
   return resources;
}

// CB0 is bound as a 32 row window of a big dynamic buffer (D3D11.1). No buffer if there's none.
inline CameraCapture::Binding GetTaaConstantsBinding(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11DeviceContext1> context1;
   if (FAILED(context->QueryInterface(context1.put())))
      return {};
   ComPtr<ID3D11Buffer> buffer;
   UINT first_constant = 0;
   UINT constant_count = 0;
   context1->CSGetConstantBuffers1(0, 1, buffer.put(), &first_constant, &constant_count);
   // Only the pointer is kept, for the map lookup: the buffer stays alive while it's bound
   return {.buffer = buffer.get(), .offset = uint64_t(first_constant) * CameraCapture::kConstantSize};
}

// Width and height, 0 x 0 for no texture
inline RenderSize GetTextureSize(ID3D11Resource* texture)
{
   uint4 size;
   DXGI_FORMAT format;
   GetResourceInfo(texture, size, format);
   return {size.x, size.y};
}

// Its format, unknown for no texture
inline DXGI_FORMAT GetTextureFormat(ID3D11Resource* texture)
{
   uint4 size;
   DXGI_FORMAT format;
   GetResourceInfo(texture, size, format);
   return format;
}
