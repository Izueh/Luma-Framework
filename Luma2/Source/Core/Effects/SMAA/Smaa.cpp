#include "Effects/SMAA/SmaaModule.hpp"
#include "Resources/ResourceDatabase.hpp"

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

Resources::Database::CustomData Parameters(UINT width, UINT height, const Options& options, bool predication)
{
   return {width, height, predication ? 2.f : 1.f, float((options.edge_detection == EdgeDetection::Luma ? 1 : 0) | (options.gamma_encoded ? 2 : 0))};
}
} // namespace SMAA
} // namespace Effects
} // namespace Luma
