#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/Shaders.hpp"
#include "Utils/Hash.hpp"
#include <cmath>

namespace Luma::Effects::XeGTAO {
namespace {

bool enabled = false;
}

void SetEnabled(bool value) { enabled = value; }

bool IsEnabled() { return enabled; }

void RegisterResources()
{
   if (!enabled) return;
   using namespace Resources::Database;
   for (const std::string name : {"xegtao_ao", "xegtao_ping"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::RuntimeTexture, .invalidation = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange});
}

void RegisterShaders()
{
   if (!enabled) return;
   using Define = std::pair<std::string_view, std::string_view>;
   constexpr std::string_view FILE = "Core/Luma_XeGTAO.hlsl";
   static constexpr Define INPUT_NORMALS[] = {{"INPUT_NORMALS", "1"}};
   static constexpr Define FINAL_APPLY[] = {{"XE_GTAO_FINAL_APPLY", "1"}};
   constexpr Shaders::Files::CustomShader SHADERS[] = {
      {.name = "XeGTAO_Prefilter", .file = FILE, .target = "cs_5_0", .entry = "prefilter_depths16x16_cs"},
      {.name = "XeGTAO_Main", .file = FILE, .target = "cs_5_0", .entry = "main_pass_cs"},
      {.name = "XeGTAO_Normals", .file = FILE, .target = "cs_5_0", .entry = "main_pass_cs", .defines = INPUT_NORMALS},
      {.name = "GTVBAO_Main", .file = FILE, .target = "cs_5_0", .entry = "gtvbao_main_pass_cs"},
      {.name = "GTVBAO_Normals", .file = FILE, .target = "cs_5_0", .entry = "gtvbao_main_pass_cs", .defines = INPUT_NORMALS},
      {.name = "XeGTAO_Denoise", .file = FILE, .target = "cs_5_0", .entry = "denoise_pass_cs"},
      {.name = "XeGTAO_Final", .file = FILE, .target = "cs_5_0", .entry = "denoise_pass_cs", .defines = FINAL_APPLY},
      {.name = "XeGTAO_Resolve", .file = FILE, .target = "cs_5_0", .entry = "resolve_cs"},
   };
   for (const Shaders::Files::CustomShader& shader : SHADERS)
      Shaders::Files::AddCustom(shader);
}

void Params::SetFov(float vertical_radians, float aspect)
{
   // Pixel-center UVs span [0,1] top to bottom. Flip Y to get view space and scale by tan(half FOV).
   const float y = std::tan(vertical_radians * 0.5f), x = y * aspect;
   ndc_to_view_mul = {2 * x, -2 * y};
   ndc_to_view_add = {-x, y};
}

bool Valid(const Params& p)
{
   return p.width >= 16 && p.height >= 16 && p.width <= 16384 && p.height <= 16384 && p.ndc_to_view_mul[0] != 0 && p.ndc_to_view_mul[1] != 0 &&
      (p.depth_unpack == DepthUnpack::Linear || (p.clip_near > 0 && p.clip_far > p.clip_near)) &&
      p.effect_radius > 0 && p.radius_multiplier > 0 && p.falloff_range > 0 && p.denoise_blur_beta > 0 && p.sample_distribution_power > 0 && p.quality <= Quality::Ultra;
}

Constants Parameters(const Params& p)
{
   return {{1.f / p.width, 1.f / p.height}, p.ndc_to_view_mul, p.ndc_to_view_add, p.clip_near, p.clip_far, p.effect_radius, p.radius_multiplier, p.falloff_range, p.final_value_power, p.denoise_blur_beta, p.sample_distribution_power, p.thin_occluder_compensation, p.noise_index, p.depth_unpack == DepthUnpack::Linear, p.reversed_depth, float(p.quality), 0};
}

std::array<uint64_t, Count> ShadersFor(const Params& p, bool normals)
{
   const auto main = p.mode == Mode::GTVBAO ? (normals ? "GTVBAO_Normals"_h : "GTVBAO_Main"_h) : (normals ? "XeGTAO_Normals"_h : "XeGTAO_Main"_h);
   return {"XeGTAO_Prefilter"_h, main, p.denoise_passes > 1 ? "XeGTAO_Denoise"_h : 0, p.denoise_passes ? "XeGTAO_Final"_h : "XeGTAO_Resolve"_h};
}

std::array<uint16_t, 4096> HilbertLut()
{
   // Mirror HilbertIndex in XeGTAO.hlsl. Only the low six bits of each coordinate affect the R2/R3 sequence.
   std::array<uint16_t, 4096> result = {};
   for (unsigned i = 0; i < result.size(); ++i)
   {
      unsigned x = i % 64, y = i / 64, index = 0;
      for (unsigned level = 32; level; level /= 2)
      {
         unsigned rx = (x & level) != 0, ry = (y & level) != 0;
         index += level * level * ((3 * rx) ^ ry);
         if (!ry)
         {
            if (rx)
            {
               x = 63 - x;
               y = 63 - y;
            }
            std::swap(x, y);
         }
      }
      result[i] = uint16_t(index);
   }
   return result;
}
} // namespace Luma::Effects::XeGTAO
