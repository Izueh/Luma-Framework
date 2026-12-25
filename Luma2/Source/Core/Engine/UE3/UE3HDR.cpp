#include "Engine/UE3/UE3HDR.hpp"

#include "Log/Log.hpp"
#include "Resources/ResourceChains.hpp"
#include "../../../../../Source/External/WDK/includes/d3d11TokenizedProgramFormat.hpp"

#include <atomic>
#include <bit>
#include <cstring>
#include <format>

namespace Luma {
namespace Engine {
namespace UE3 {
namespace HDR {
namespace {

// Types
enum class UE3PostProcessPass : uint8_t
{
   Unknown,
   LUTBuilder,
   Tonemap
};

struct UE3PostProcess
{
   UE3PostProcessPass pass = UE3PostProcessPass::Unknown;
   uint8_t lut_count = 0;
   uint8_t tone_mode = 0;
   bool grain = false;
   bool translucency = false;
   bool generic_tonemap_layout = false;
};

// State
std::atomic<uint32_t> g_tracked = 0;
std::atomic<bool> g_logged_active = false;
std::atomic<bool> g_active = false;

// Helpers
// DXBC operands with fixed indices into the packed global constant buffer.
void VisitCb0Reads(const auto& word, size_t begin, size_t end, const auto& visit)
{
   for (size_t j = begin; j + 2 < end; ++j)
   {
      const uint32_t operand = word(j);
      if (DECODE_D3D10_SB_OPERAND_TYPE(operand) != D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER ||
         DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand) != D3D10_SB_OPERAND_INDEX_2D ||
         DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32 ||
         DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
         continue;

      size_t index = j + 1;
      for (uint32_t token = operand; index < end && DECODE_IS_D3D10_SB_OPERAND_EXTENDED(token);)
         token = word(index++);
      if (index + 1 >= end || word(index) != 0)
         continue;

      uint32_t mask = 0;
      switch (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(operand))
      {
      case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE:
         mask = D3D10_SB_OPERAND_4_COMPONENT_MASK_X << DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(operand);
         break;
      case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE:
         for (uint32_t channel = 0; channel < 4; ++channel)
            mask |= D3D10_SB_OPERAND_4_COMPONENT_MASK_X << DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(operand, channel);
         break;
      default:
         mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(operand);
         break;
      }
      visit(word(index + 1), mask);
   }
}

// "code" is Core's instruction stream, without the DXBC/program headers.
UE3PostProcess DetectUE3PostProcess(const void* code, size_t size, UE::Layout layout)
{
   if (!code || size % 4 != 0)
      return {};

   auto word = [&](size_t i) { uint32_t v; std::memcpy(&v, static_cast<const uint8_t*>(code) + i * 4, 4); return v; };
   uint32_t textures = 0;
   unsigned samples = 0;
   bool has_fraction = false, has_slice_floor = false, has_power = false;
   bool lut_origin_x = false, lut_origin_y = false, lut_gamma = false, lut_floor = false;
   bool tone_slice = false, tone_offset = false, tone_luma = false, tone_bloom = false;
   bool cheap_curve_a = false, cheap_curve_b = false, depth_parameters = false;
   uint64_t constants = 0;
   for (size_t i = 0, words = size / 4; i < words;)
   {
      const auto token = word(i);
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            return {};
         length = word(i + 1);
         if (length < 2 || length > words - i)
            return {};
         i += length;
         continue;
      }
      if (length == 0 || length > words - i)
         return {};

      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE)
      {
         if (length < 4 || DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token) ||
            DECODE_D3D10_SB_RESOURCE_DIMENSION(token) != D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D || word(i + 2) >= 16)
            return {};
         textures |= 1u << word(i + 2);
      }
      if (opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && length == 4)
         depth_parameters |= word(i + 2) == 2 && word(i + 3) == 2;
      samples += opcode == D3D10_SB_OPCODE_SAMPLE || opcode == D3D10_SB_OPCODE_SAMPLE_L || opcode == D3D10_SB_OPCODE_SAMPLE_B;
      has_fraction |= opcode == D3D10_SB_OPCODE_FRC;
      has_slice_floor |= opcode == D3D10_SB_OPCODE_ROUND_NI;
      has_power |= opcode == D3D10_SB_OPCODE_EXP;
      if (opcode != D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER)
      {
         VisitCb0Reads(word, i + 1, i + length, [&](uint32_t reg, uint32_t) {
            if (reg < 64)
               constants |= uint64_t(1) << reg;
         });
      }

      for (size_t j = i + 1; j < i + length; ++j)
      {
         const auto operand = word(j);
         cheap_curve_a |= operand == std::bit_cast<uint32_t>(0.187f);
         cheap_curve_b |= operand == std::bit_cast<uint32_t>(1.035f);
         lut_origin_x |= operand == std::bit_cast<uint32_t>(-0.5f / 256.0f);
         lut_origin_y |= operand == std::bit_cast<uint32_t>(-0.5f / 16.0f);
         lut_gamma |= operand == std::bit_cast<uint32_t>(2.2f);
         lut_floor |= operand == std::bit_cast<uint32_t>(1e-8f);
         tone_slice |= operand == std::bit_cast<uint32_t>(14.9999f);
         tone_offset |= operand == std::bit_cast<uint32_t>(0.5f / 16.0f);
         if (opcode == D3D10_SB_OPCODE_DP3 && j + 2 < i + length)
         {
            tone_luma |= operand == std::bit_cast<uint32_t>(0.299f) && word(j + 1) == std::bit_cast<uint32_t>(0.587f) && word(j + 2) == std::bit_cast<uint32_t>(0.114f);
            tone_bloom |= operand == std::bit_cast<uint32_t>(0.3f) && word(j + 1) == std::bit_cast<uint32_t>(0.59f) && word(j + 2) == std::bit_cast<uint32_t>(0.11f);
         }
      }
      i += length;
   }

   const auto reads = [&](uint32_t slot) { return (constants & (uint64_t(1) << slot)) != 0; };
   const auto texture_count = uint8_t(std::popcount(textures));
   if (textures != (1u << texture_count) - 1)
      return {};
   if (layout == UE::Layout::Shadows)
   {
      // Older UE3 interface: no bloom/luma output, baked shoulder, depth-based blur.
      if (textures == 7 && samples == 4 && has_slice_floor && tone_slice && tone_offset &&
         cheap_curve_a && cheap_curve_b && depth_parameters && reads(4) && reads(7) && reads(8))
         return {UE3PostProcessPass::Tonemap, 0, 1, false, false, true};
      if (texture_count <= 4 && samples == texture_count && has_fraction && has_power &&
         lut_origin_x && lut_origin_y && reads(0) && reads(1) && reads(2) && reads(3) && reads(4) && reads(5) && reads(7))
         return {UE3PostProcessPass::LUTBuilder, texture_count};
      return {};
   }
   if (texture_count <= 4 && samples == texture_count && has_fraction && has_power &&
      lut_origin_x && lut_origin_y && lut_gamma && lut_floor && reads(5) && reads(9) && reads(10) && reads(13))
      return {UE3PostProcessPass::LUTBuilder, texture_count};
   if (layout == UE::Layout::GetEven)
   {
      // Get Even binds scene depth at t0 and uses a different layout for the shoulder, grain and half-res composite.
      constexpr uint64_t get_even_globals = (1ull << 55) | (1ull << 56) | (1ull << 57) | (1ull << 59);
      if (textures == 0x3F && samples == 7 && depth_parameters && constants == get_even_globals &&
         has_slice_floor && tone_slice && tone_offset && tone_luma && tone_bloom)
         return {UE3PostProcessPass::Tonemap, 0, 1, true, false, true};
      return {};
   }
   if (layout == UE::Layout::Bulletstorm)
   {
      // 0xF74269C4 samples the outline mask nine times and binds the grading LUT at t5.
      constexpr uint64_t bulletstorm_globals = (1ull << 50) | (1ull << 53) | (1ull << 54) | (1ull << 56) | (1ull << 57);
      if (textures == 0x7F && samples == 16 && constants == bulletstorm_globals &&
         has_slice_floor && tone_slice && tone_offset && tone_bloom && has_power)
         return {UE3PostProcessPass::Tonemap, 0, 1, false, false, true};
      return {};
   }
   if (samples >= 4 && has_slice_floor && tone_slice && tone_offset && tone_luma && tone_bloom && reads(47))
   {
      const bool grain = reads(48);
      const auto base_textures = 4 + int(grain);
      const bool generic = reads(51) && !reads(52) && (texture_count == base_textures || texture_count == base_textures + 1);
      const uint8_t mode = reads(50) ? 2 : reads(49) ? 1
                                                     : 0;
      return {UE3PostProcessPass::Tonemap, 0, mode, grain, texture_count == base_textures + 1, generic};
   }
   return {};
}
} // namespace

void Track(State& state, const UE::CombineLUT::Options& options, uint32_t hash, std::span<const uint8_t> code)
{
   const auto pass = DetectUE3PostProcess(code.data(), code.size(), options.GetLayout());
   uint64_t program = 0;
   if (pass.pass == UE3PostProcessPass::LUTBuilder)
   {
      const UE::CombineLUT::Permutation p{300, pass.lut_count, UE::CombineLUT::Dimensions::Unwrapped2D};
      auto defines = p.Defines();
      program = UE::RegisterShader(p.Key(), "UE3/Luma_CombineLUT_UE3.hlsl", "main", false, {defines.begin(), defines.end()}, options.game_define);
   }
   else if (pass.pass == UE3PostProcessPass::Tonemap && pass.generic_tonemap_layout)
   {
      UE::Tonemap::Permutation p{300};
      p.ue3_tonemap_mode = pass.tone_mode;
      p.features = uint16_t((pass.grain ? UE::Tonemap::GrainIntensity : 0) | (pass.translucency ? UE::Tonemap::Translucency : 0));
      if (p.IsValid())
         program = UE::Tonemap::RegisterTonemapShader(p, options.game_define);
   }
   if (program)
   {
      bool inserted = false;
      {
         std::scoped_lock lock(state.mutex);
         inserted = state.shaders.emplace(hash, program).second;
      }
      if (inserted)
      {
         if (pass.pass == UE3PostProcessPass::Tonemap)
            Resources::Chains::AddSeed(hash, {.rtv_slots = {0}, .mode = Resources::Chains::Mode::DirectAndIndirect});
         g_tracked.fetch_add(1, std::memory_order_relaxed);
         Log::Info("UE3::HDR: tracked {} shader 0x{:08X}",
            pass.pass == UE3PostProcessPass::LUTBuilder ? "LUT builder" : "tonemap", hash);
      }
   }
}

Game::DrawResult DrawPass(State& state, const Game::D3D11::Call& call)
{
   if (!call.draw)
      return Game::DrawResult::None;
   std::scoped_lock lock(state.mutex);
   const auto it = state.shaders.find(call.hashes[size_t(ShaderStage::Pixel)]);
   if (it == state.shaders.end())
      return Game::DrawResult::None;
   const auto result = UE::ReplacePixelShader(call, it->second);
   if (result == Game::DrawResult::Replaced)
   {
      g_active.store(true, std::memory_order_relaxed);
      if (!g_logged_active.exchange(true, std::memory_order_relaxed))
         Log::Info("UE3::HDR: replacement pass active");
   }
   return result;
}

std::string GetStatus()
{
   const uint32_t tracked = g_tracked.load(std::memory_order_relaxed);
   return std::format("{} (shaders={})", g_active.load(std::memory_order_relaxed) ? "Active" : (tracked > 0 ? "Tracked" : "Waiting"), tracked);
}
} // namespace HDR
} // namespace UE3
} // namespace Engine
} // namespace Luma
