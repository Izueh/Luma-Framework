#include "Effects/SMAA/SmaaModule.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/Shaders.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace {

bool enabled = false;
}

void SetEnabled(bool value) { enabled = value; }

bool IsEnabled() { return enabled; }

void RegisterResources()
{
   if (!enabled)
      return;
   using namespace Resources::Database;
   for (const std::string name : {"smaa_area_tex", "smaa_area_tex_sharp_u", "smaa_search_tex"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::Texture, .file = name + ".dds"});
   for (const std::string name : {"smaa_edges", "smaa_weights", "smaa_source", "smaa_edge_source", "smaa_predication"})
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::RuntimeTexture, .invalidation = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange});
}

void RegisterShaders()
{
   if (!enabled)
      return;
   using Define = std::pair<std::string_view, std::string_view>;
   constexpr std::string_view FILE = "Core/Luma_SMAA.hlsl";
   static constexpr Define WEIGHTS[] = {{"WEIGHTS", "1"}};
   static constexpr Define SHARP_U[] = {{"WEIGHTS", "1"}, {"SHARP_U", "1"}};
   static constexpr Define BLEND[] = {{"BLEND_PASS", "1"}};
   constexpr Shaders::Files::CustomShader SHADERS[] = {
      {.name = "SMAA_Edge_VS", .file = FILE, .target = "vs_5_0", .entry = "smaa_edge_detection_vs"},
      {.name = "SMAA_Edge_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_edge_detection_ps"},
      {.name = "SMAA_Weights_VS", .file = FILE, .target = "vs_5_0", .entry = "smaa_blending_weight_calculation_vs"},
      {.name = "SMAA_Weights_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_blending_weight_calculation_ps", .defines = WEIGHTS},
      {.name = "SMAA_SharpU_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_blending_weight_calculation_ps", .defines = SHARP_U},
      {.name = "SMAA_Blend_VS", .file = FILE, .target = "vs_5_0", .entry = "smaa_neighborhood_blending_vs"},
      {.name = "SMAA_Blend_PS", .file = FILE, .target = "ps_5_0", .entry = "smaa_neighborhood_blending_ps", .defines = BLEND},
   };
   for (const Shaders::Files::CustomShader& shader : SHADERS)
      Shaders::Files::AddCustom(shader);
}

Resources::Database::CustomData Parameters(UINT width, UINT height, const Options& options, bool predication)
{
   return {width, height, predication ? 2.f : 1.f, float((options.edge_detection == EdgeDetection::Luma ? 1 : 0) | (options.gamma_encoded ? 2 : 0))};
}
} // namespace SMAA
} // namespace Effects
} // namespace Luma
