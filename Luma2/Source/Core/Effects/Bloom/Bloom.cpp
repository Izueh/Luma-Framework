#include "Effects/Bloom/BloomModule.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/Shaders.hpp"
#include <algorithm>
#include <cmath>
#include <bit>

namespace Luma::Effects::Bloom {
namespace {

bool enabled = false;
std::array<uint64_t, SOURCE> entries;
} // namespace

void SetEnabled(bool value) { enabled = value; }

bool IsEnabled() { return enabled; }

uint64_t Entry(unsigned index) { return entries[index]; }

void RegisterResources()
{
   if (!enabled) return;
   using namespace Resources::Database;
   auto add = [](const std::string& name) {
      Register({.name_hash = Utils::Hash::Name(name), .name = name, .kind = Kind::RuntimeTexture, .invalidation = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange});
   };
   add("bloom_source");
   add("bloom_detail");
   for (unsigned i = 0; i < SOURCE; ++i)
   {
      const auto name = "bloom_level_" + std::to_string(i);
      entries[i] = Utils::Hash::Name(name);
      add(name);
   }
}

void RegisterShaders()
{
   if (!enabled) return;
   constexpr std::string_view FILE = "Core/Luma_Bloom.hlsl";
   constexpr Shaders::Files::CustomShader SHADERS[] = {
      {.name = "Bloom_VS", .file = FILE, .target = "vs_5_0", .entry = "bloom_main_vs"},
      {.name = "Bloom_Downsample_PS", .file = FILE, .target = "ps_5_0", .entry = "bloom_downsample_ps"},
      {.name = "Bloom_Prefilter_PS", .file = FILE, .target = "ps_5_0", .entry = "bloom_prefilter_ps"},
      {.name = "Bloom_Upsample_PS", .file = FILE, .target = "ps_5_0", .entry = "upsample"},
      {.name = "Bloom_Combine_PS", .file = FILE, .target = "ps_5_0", .entry = "combine"},
   };
   for (const Shaders::Files::CustomShader& shader : SHADERS)
      Shaders::Files::AddCustom(shader);
}

Pyramid Plan(const Params& p, Math::uint2 source, Math::uint2 target)
{
   Pyramid plan;
   if (!p.mip_count || !(p.scale > 0 && p.scale <= 1) || !(p.scatter >= 0 && p.scatter <= 1) ||
      !(p.threshold >= 0 && p.soft_knee >= 0 && p.filter_radius >= 0 && p.intensity >= 0) ||
      !std::isfinite(p.threshold + p.soft_knee + p.filter_radius + p.intensity))
      return plan;
   Math::uint2 size = {std::max(1u, UINT(source.x * p.scale)), std::max(1u, UINT(source.y * p.scale))};
   unsigned levels = 0;
   // As in DrawBloom, resize one axis at a time. Apply the bright pass only after both filters.
   while (levels < std::min(MAX_MIPS, p.mip_count))
   {
      const float sigma = levels < p.sigmas.size() ? p.sigmas[levels] : p.sigma;
      if (!(sigma >= 0.25f && sigma <= 16.f)) return {};
      unsigned x = levels, y = MAX_MIPS + levels;
      plan.passes[plan.count++] = {"Bloom_Downsample_PS"_h, plan.result, SOURCE, x, {size.x, source.y}, {UINT(!levels && p.karis) * 2, std::bit_cast<UINT>(sigma)}};
      plan.passes[plan.count++] = {levels ? "Bloom_Downsample_PS"_h : "Bloom_Prefilter_PS"_h, x, SOURCE, y, size, {1, std::bit_cast<UINT>(sigma), p.threshold, p.soft_knee}};
      plan.result = y;
      ++levels;
      if (size.x == 1 && size.y == 1) break;
      source = size;
      size = {std::max(1u, size.x / 2), std::max(1u, size.y / 2)};
   }
   // Legacy DrawBloom blended both inputs with a factor of 0.5. Read both explicitly for identical behavior across APIs.
   while (--levels)
   {
      unsigned i = levels - 1, output = 2 * MAX_MIPS + i;
      plan.passes[plan.count++] = {"Bloom_Upsample_PS"_h, plan.result, MAX_MIPS + i, output, plan.passes[2 * i + 1].size, {0, 0, p.filter_radius, p.scatter}};
      plan.result = output;
   }
   if (target.x)
      plan.passes[plan.count++] = {"Bloom_Combine_PS"_h, SOURCE, plan.result, TARGET, target, {UINT(p.lerp), 0, p.intensity}};
   return plan;
}
} // namespace Luma::Effects::Bloom
