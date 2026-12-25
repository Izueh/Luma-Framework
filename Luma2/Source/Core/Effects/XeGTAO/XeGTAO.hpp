#pragma once
#include <array>
#include <cstdint>

namespace Luma::Effects::XeGTAO {

enum class Quality : uint8_t
{
   Low,
   Medium,
   High,
   VeryHigh,
   Ultra
};
enum class Mode : uint8_t
{
   XeGTAO,
   GTVBAO
};
enum class DepthUnpack : uint8_t
{
   NDC,
   Linear
};

struct Params
{
   // Full resolution, at least 16 x 16 for the five-mip depth pyramid.
   uint32_t width = 0, height = 0;
   // Positive view Z. Use SetFov or supply the UV-to-view transform directly for an off-center projection.
   std::array<float, 2> ndc_to_view_mul = {2, -2}, ndc_to_view_add = {-1, 1};
   // NDC is D3D device depth in [0,1]. Linear inputs and effect_radius use the same view-space units.
   float clip_near = 0.1f, clip_far = 1000.f;
   bool reversed_depth = false;
   DepthUnpack depth_unpack = DepthUnpack::NDC;
   float effect_radius = 0.5f, radius_multiplier = 1.457f, falloff_range = 0.615f, final_value_power = 1.5f;
   float denoise_blur_beta = 1.2f, sample_distribution_power = 2.f, thin_occluder_compensation = 0.f;
   Quality quality = Quality::Medium;
   Mode mode = Mode::XeGTAO;
   uint32_t denoise_passes = 2; // 0 resolves without spatial filtering
   uint32_t noise_index = 0; // Advance once per frame when using temporal accumulation.
   void SetFov(float vertical_radians, float aspect);
};
} // namespace Luma::Effects::XeGTAO
