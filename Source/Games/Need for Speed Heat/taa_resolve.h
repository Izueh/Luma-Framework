#pragma once

#include <bit>

#include "camera.h"
#include "camera_capture.h"

// The game's TAA resolve compute shaders: in game, and in the garage and menus. Bindings: t0 depth, t1 motion vectors, t3 color, t4 last
// frame's history, u2 the resolved color (what everything after reads), u3 this frame's history (next frame's t4), CB0 its constants.
inline bool IsTaaResolve(const ShaderHashesList<OneShaderPerPipeline>& hashes)
{
   constexpr uint32_t kInGameHash = 0xB90793E7;
   constexpr uint32_t kGarageAndMenusHash = 0x5BA245F1;
   return hashes.Contains(kInGameHash, ShaderStages::Compute) || hashes.Contains(kGarageAndMenusHash, ShaderStages::Compute);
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

// The TAA's constant rows SR uses, read from the game's memory
struct TaaConstants
{
   float rows[25][4];

   // Row 0: width and height as uint, then their reciprocals
   RenderSize GetSize() const
   {
      return {std::bit_cast<uint32_t>(rows[0][0]), std::bit_cast<uint32_t>(rows[0][1])};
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
