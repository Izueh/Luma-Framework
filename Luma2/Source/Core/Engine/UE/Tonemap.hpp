#pragma once

#include "Engine/UE/CombineLUT.hpp"

#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {
namespace Tonemap {

enum Feature : uint16_t
{
   ColorMatrix = 0x0002,
   ShadowTint = 0x0004,
   Contrast = 0x0008,
   GrainJitter = 0x0010,
   GrainIntensity = 0x0020,
   GrainQuantization = 0x0040,
   Bloom = 0x0080,
   Translucency = 0x0100,
   Vignette = 0x0200,
   ColoredVignette = 0x0400,
   Fringe = 0x2000,
   Grading = 0x4000,
};

struct Permutation
{
   uint16_t version = 0;
   uint16_t features = 0;
   bool volume_lut = true;
   bool vertex_exposure = true;

   uint8_t ue3_tonemap_mode = 1;

   static constexpr bool IsSupportedVersion(uint16_t version)
   {
      return version >= 300 && version <= 407;
   }

   constexpr bool IsUE3() const
   {
      return version >= 300 && version < 400;
   }

   constexpr bool IsLegacyUE4() const
   {
      return version >= 400 && version <= 407;
   }

   constexpr bool IsValid() const
   {
      if (IsUE3())
         return ue3_tonemap_mode <= 2 && (features & ~(GrainIntensity | Translucency)) == 0;

      // Later tonemappers use the combined tone/grade LUT, we don't have a full replacement at the moment
      if (!IsLegacyUE4())
         return false;

      // Unsupported feature
      if ((features & ~(ColorMatrix | ShadowTint | Contrast | GrainJitter | GrainIntensity | GrainQuantization | Bloom | Vignette | ColoredVignette | Fringe | Grading)) != 0)
         return false;

      // Unexpected features
      if (version < 403 && (features & Fringe))
         return false;
      if (version < 405 && (features & Grading))
         return false;

      return true;
   }

   constexpr uint32_t Key() const
   {
      const uint32_t layout = IsUE3() ? uint32_t(ue3_tonemap_mode) : (uint32_t(volume_lut) << 1) | uint32_t(vertex_exposure);
      return 0xD0000000u | (uint32_t(version) << 17) | (uint32_t(features) << 2) | layout;
   }

   constexpr const char* FileName() const
   {
      return IsLegacyUE4() ? "Luma_Tonemap_UE4_Legacy" : (IsUE3() ? "Luma_Tonemap_UE3" : nullptr);
   }

   std::array<std::pair<const char*, std::string>, 4> Defines() const
   {
      if (IsUE3())
         return {{
            {"LUMA_UE_VERSION", std::to_string(version)},
            {"UE3_TONEMAP_MODE", std::to_string(ue3_tonemap_mode)},
            {"UE3_NOISE", (features & GrainIntensity) ? "1" : "0"},
            {"UE3_TRANSLUCENCY", (features & Translucency) ? "1" : "0"},
         }};
      return {{
         {"LUMA_UE_VERSION", std::to_string(version)},
         {"UE4_TONEMAP_FEATURES", std::to_string(features)},
         {"UE4_VOLUME_LUT", volume_lut ? "1" : "0"},
         {"UE4_VERTEX_EXPOSURE", vertex_exposure ? "1" : "0"},
      }};
   }
};

struct Options
{
   CombineLUT::Options lut;
   bool enabled = true;
   bool soften = true;
   bool patch_cas = false;
   void (*after_tonemap)(const Game::D3D11::Call&) = nullptr;
   void (*after_tonemap_d3d12)(const Game::D3D12::Call&) = nullptr;
};

struct State
{
   std::mutex mutex;
   std::unordered_map<uint32_t, uint64_t> tonemappers;
   std::unordered_set<const void*> outputs;
   bool upgraded_tonemap_active = false;
   bool hdr = false;
};

template <class Callback>
void ForEachPermutation(uint16_t version, Callback&& callback)
{
   if (Permutation{version}.IsUE3())
   {
      for (uint8_t mode = 0; mode <= 2; ++mode)
         for (bool noise : {false, true})
            for (bool translucency : {false, true})
            {
               Permutation p{version};
               p.ue3_tonemap_mode = mode;
               p.features = uint16_t((noise ? GrainIntensity : 0) | (translucency ? Translucency : 0));
               callback(p);
            }
      return;
   }
   if (!Permutation{version}.IsLegacyUE4())
      return;
   // Desktop feature combinations, excluding the gamma-only bypass.
   constexpr std::array<uint16_t, 10> masks{0x6FE, 0x2CE, 0xCE, 0xCA, 0xC8, 0x6BE, 0x28E, 0x8E, 0x8A, 0x88};
   for (auto features : masks)
   {
      if (version >= 403 && (features & Vignette))
         features |= Fringe;
      for (bool grading : {false, true})
      {
         if (grading && version < 405)
            continue;
         for (bool volume : {false, true})
         {
            // Without grading, LUT dimensions have no effect on the shader.
            if (version >= 405 && !grading && !volume)
               continue;
            for (bool exposure : {false, true})
               callback(Permutation{version, uint16_t(features | (grading ? Grading : 0)), volume, exposure});
         }
      }
   }
}

bool IsLegacyTonemapShader(const void* code, size_t size);
bool IsModernTonemapShader(const void* code, size_t size);
bool IsTonemapperShader(uint16_t version, std::span<const uint8_t> code);
std::optional<Permutation> DeterminePermutationFromBytecode(uint16_t version, const void* code, size_t size, Layout layout = Layout::Stock);
uint64_t RegisterTonemapShader(const Permutation& permutation, std::string_view game_define);

void Register();
void Track(State& state, const Options& options, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code);
std::optional<std::vector<uint8_t>> Patch(const Options& options, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container);
#if LUMA_USE_DXP
std::optional<Shaders::Patching::PatchOutput> UpgradeToSM51(std::span<const uint8_t> container, std::span<const uint8_t> code, uint32_t hash);
#endif
bool IsTonemapper(State& state, uint32_t hash);
Game::DrawResult DrawPass(State& state, CombineLUT::State* lut, const Options& options, const Game::D3D11::Call& call);
Game::DrawResult DrawPass(State& state, CombineLUT::State* lut, const Options& options, const Game::D3D12::Call& call);
void Gate(State& state, const Game::D3D11::Call& call);
void Gate(State& state, const Game::D3D12::Call& call);
void Present(State& state);
std::string GetStatus();
} // namespace Tonemap
} // namespace UE
} // namespace Engine
} // namespace Luma
