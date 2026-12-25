#include "Engine/UE/Tonemap.hpp"

#include "Display/DisplayMode.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderStore.hpp"
#include "System/Paths.hpp"
#include "../../../../../Source/External/WDK/includes/d3d11TokenizedProgramFormat.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#if LUMA_USE_DXP
#include <dxp/sm5/Recipe.hpp>
#endif

namespace Luma {
namespace Engine {
namespace UE {
namespace Tonemap {
namespace {

// Constants
constexpr std::string_view CLAMP = "Global/SM5/PS/UE_PostTonemapOutputClamp.recipe.yml";
constexpr std::string_view SETTING = "Recipes.Global/SM5/PS/UE_PostTonemapOutputClamp.recipe.yml";
constexpr std::array<uint32_t, 3> BT601_A{0x3e991687, 0x3f1645a2, 0x3de978d5};
constexpr std::array<uint32_t, 3> BT601_B{0x3e99999a, 0x3f170a3d, 0x3de147ae};
constexpr std::array<uint32_t, 3> BT709{0x3e59b3d0, 0x3f371759, 0x3d93dd98};
constexpr std::array<uint32_t, 9> SCALE_A{0, 0x3f780000, 0x3f780000, 0x3f780000, 0x4002, 0, 0x3c800000, 0x3c800000, 0x3c800000};
constexpr std::array<uint32_t, 9> SCALE_B{0x3f780000, 0x3f780000, 0x3f780000, 0, 0x4002, 0x3c800000, 0x3c800000, 0x3c800000, 0};

// Types
using Call = Game::D3D11::Call;
using CombineLUT::Upgrades;
using Microsoft::WRL::ComPtr;

struct LutBinding
{
   uint32_t slot = 0;
   bool is_3d = true;
};

// State
std::atomic<uint32_t> g_tracked_tonemappers = 0;
std::atomic<uint32_t> g_patched_shaders = 0;
std::atomic<uint32_t> g_sm51_upgraded_tonemappers = 0;
std::atomic<bool> g_active = false;
std::atomic<bool> g_logged_tracked = false;
std::atomic<bool> g_logged_patched = false;
std::atomic<bool> g_logged_sm51_upgrade = false;
std::atomic<bool> g_logged_sm51_fallback = false;
std::atomic<bool> g_logged_active = false;

// Helpers
constexpr auto Triple(float x) { return std::array{x, x, x}; }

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

bool Has(std::span<const uint8_t> code, const auto& pattern)
{
   for (size_t i = 0; i + sizeof(pattern) <= code.size(); i += 4)
      if (!std::memcmp(code.data() + i, &pattern, sizeof(pattern)))
         return true;
   return false;
}

void Replace(std::span<uint8_t> code, const auto& pattern, const auto& replacement)
{
   static_assert(sizeof(pattern) == sizeof(replacement));
   for (size_t i = 0; i + sizeof(pattern) <= code.size(); i += 4)
      if (!std::memcmp(code.data() + i, &pattern, sizeof(pattern)))
         std::memcpy(code.data() + i, &replacement, sizeof(replacement));
}

bool IsTone(uint16_t version, std::span<const uint8_t> code)
{
   if (version >= 508)
      return IsModernTonemapShader(code.data(), code.size());
   return version >= 408 && Has(code, Triple(1.05f)) && Has(code, Triple(1.f / 14.f)) &&
      ((Has(code, BT601_A) && (Has(code, SCALE_A) || Has(code, SCALE_B))) || (Has(code, 543.31f) && Has(code, 493013.f)));
}

// Replaces the vector immediates that have the same value in their xyz (or yzw) lanes and 0 in the other one, e.g. "l(14.0, 14.0, 14.0, 0.0)".
// Returns how many were replaced.
size_t ReplaceImmediateTriples(std::byte* code, size_t size, float from, float to)
{
   size_t count = 0;
   const size_t dwords = size / sizeof(float);
   const auto get = [code](size_t i) { float value; std::memcpy(&value, code + i * sizeof(float), sizeof(float)); return value; };
   for (size_t i = 0; i + 4 <= dwords; ++i)
   {
      const float a = get(i), b = get(i + 1), c = get(i + 2), d = get(i + 3);
      size_t first;
      if (a == from && b == from && c == from && d == 0.f)
         first = i;
      else if (a == 0.f && b == from && c == from && d == from)
         first = i + 1;
      else
         continue;
      for (size_t j = 0; j < 3; ++j)
         std::memcpy(code + (first + j) * sizeof(float), &to, sizeof(float));
      ++count;
      i += 3;
   }
   return count;
}

// The linear value the LUT input log encoding maps 0 to, for a given stops range (~0.00267 at 14)
float GetLogZero(float log_range = CombineLUT::OriginalLogRange) { return std::exp2((-444.f / 1023.f) * log_range) * 0.18f; }

// Changes the stops range of the LUT input log encoding (from the vanilla 14) in the tonemappers ("encoder") or in the game's LUT builders ("decoder").
// Expects the early log fix to already have been applied to it (if it was going to be). Returns false if nothing matched.
bool PatchCombinedLUTLogRange(std::byte* code, size_t size, float log_range, bool encoder)
{
   // The vanilla immediates exactly as the shader compiler folded them (they'd likely not match if computed here)
   constexpr float original_range = CombineLUT::OriginalLogRange;
   constexpr float original_inverse_range = 0.071428575f; // 1 / 14
   constexpr float original_encode_offset = 0.6107269525527954f; // -log2(0.18) / 14 + 444 / 1023
   constexpr float original_decode_offset = -6.07624626159668f; // -444 / 1023 * 14
   constexpr float original_zero = 0.002667719265446067f;
   constexpr float original_normalized_zero = 0.014820662327110767f; // "original_zero" / 0.18
   const float zero = GetLogZero(log_range);
   if (encoder)
   {
      // "log2(x) / range - log2(0.18) / range + 444 / 1023" (4.11+), or "log2(x / 0.18) / range + 444 / 1023" (4.8-4.10, whose offset doesn't depend on the range).
      // The black offset (added to "x" before the log) is in the same space as "x".
      const size_t scales = ReplaceImmediateTriples(code, size, original_inverse_range, 1.f / log_range);
      ReplaceImmediateTriples(code, size, original_encode_offset, -std::log2(0.18f) / log_range + 444.f / 1023.f);
      ReplaceImmediateTriples(code, size, original_zero, zero);
      ReplaceImmediateTriples(code, size, original_normalized_zero, zero / 0.18f);
      return scales != 0;
   }
   // "exp2((x - 444 / 1023) * range) * 0.18 - zero", with the subtraction and multiplication either split or fused
   size_t scales = ReplaceImmediateTriples(code, size, original_range, log_range);
   scales += ReplaceImmediateTriples(code, size, original_decode_offset, (-444.f / 1023.f) * log_range);
   ReplaceImmediateTriples(code, size, -original_zero, -zero);
   return scales != 0;
}

std::unique_ptr<std::byte[]> PatchCas(const std::byte* code, size_t& size)
{
   // Sifu runs CAS before tonemapping. Its third mul_sat clips the sharpened scene color before undoing pre-exposure.
   const auto* tokens = reinterpret_cast<const uint32_t*>(code);
   unsigned mul_sat_count = 0;
   for (size_t i = 0, length; i + 15 <= size / sizeof(uint32_t); i += length)
   {
      const auto* mul = tokens + i;
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(mul[0]);
      length = opcode == D3D10_SB_OPCODE_CUSTOMDATA ? mul[1] : DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(mul[0]);
      if (!length || length > size / sizeof(uint32_t) - i)
         break;
      if (opcode != D3D10_SB_OPCODE_MUL || !(mul[0] & D3D10_SB_INSTRUCTION_SATURATE_MASK) || ++mul_sat_count != 3)
         continue;

      // mul_sat rN.xyz/yzw, ... followed by mul rN.xyz/yzw, rN, cbX[Y]
      if (length != 7 || (mul[1] != 0x00100072 && mul[1] != 0x001000E2))
         break;
      const auto* exposure = mul + length;
      if (exposure[0] != 0x08000038 || exposure[1] != mul[1] || exposure[2] != mul[2] ||
         exposure[4] != mul[2] || DECODE_D3D10_SB_OPERAND_TYPE(exposure[5]) != D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER)
         break;

      // Keep max(0, color) so negative sharpening overshoot doesn't subtract from bloom.
      const uint32_t max_zero[] = {0x07000034, mul[1], mul[2], 0x00100E46, mul[2], 0x00004001, 0};
      const size_t offset = (i + length) * sizeof(uint32_t);
      auto patched = std::make_unique<std::byte[]>(size + sizeof(max_zero));
      std::memcpy(patched.get(), tokens, offset);
      reinterpret_cast<uint32_t*>(patched.get())[i] &= ~D3D10_SB_INSTRUCTION_SATURATE_MASK;
      std::memcpy(patched.get() + offset, max_zero, sizeof(max_zero));
      std::memcpy(patched.get() + offset + sizeof(max_zero), exposure, size - offset);
      size += sizeof(max_zero);
      return patched;
   }
   return nullptr;
}

void PatchRaster(std::byte* source_code, size_t size, uint32_t upgraded_combined_lut_size)
{
   constexpr uint32_t default_combined_lut_size = 32;
   constexpr float last_slice = float(default_combined_lut_size - 1);
   constexpr float original_uv_scale = float(default_combined_lut_size) / last_slice;
   constexpr float original_uv_bias = -0.5f / last_slice;
   constexpr std::array slice_literal{1.f / last_slice};
   constexpr std::array scale_literal{original_uv_scale, original_uv_scale, 0.f, 0.f};
   constexpr std::array bias_literal{original_uv_bias, original_uv_bias, 0.f, 0.f};

   auto word = [&](size_t index) {
      uint32_t value;
      std::memcpy(&value, source_code + index * sizeof(value), sizeof(value));
      return value;
   };
   // The PQ (HDR output devices) branch doesn't fold its math into a mad: "add uv, -0.5/32" then "mul uv, 32/31". Optional, as only the newer versions have it.
   constexpr std::array separate_bias_literal{-0.5f / float(default_combined_lut_size), -0.5f / float(default_combined_lut_size), 0.f, 0.f};
   size_t separate_scale_offset = 0, separate_bias_offset = 0;
   bool separate_valid = true;
   size_t slice_offset = 0, scale_offset = 0, bias_offset = 0;
   bool valid = size % sizeof(uint32_t) == 0;
   for (size_t i = 0, words = size / sizeof(uint32_t); valid && i < words;)
   {
      const uint32_t token = word(i);
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      const bool custom_data = opcode == D3D10_SB_OPCODE_CUSTOMDATA;
      const size_t length = custom_data ? (i + 1 < words ? word(i + 1) : 0) : DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      if (length < (custom_data ? 2u : 1u) || length > words - i)
      {
         valid = false;
         break;
      }
      size_t operand_index = i + 1;
      const size_t end = i + length;
      i = end;
      if ((opcode != D3D10_SB_OPCODE_MUL && opcode != D3D10_SB_OPCODE_MAD && opcode != D3D10_SB_OPCODE_ADD) || DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token))
         continue;

      auto read_register = [&](bool destination) {
         if (operand_index == end)
            return false;
         const uint32_t operand = word(operand_index);
         const auto type = DECODE_D3D10_SB_OPERAND_TYPE(operand);
         if ((type != D3D10_SB_OPERAND_TYPE_TEMP && (destination || type != D3D10_SB_OPERAND_TYPE_INPUT)) ||
            DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand) != D3D10_SB_OPERAND_INDEX_1D ||
            DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
            return false;

         size_t index = operand_index + 1;
         for (uint32_t current = operand; index < end && DECODE_IS_D3D10_SB_OPERAND_EXTENDED(current);)
            current = word(index++);
         if (index == end)
            return false;
         operand_index = index + 1; // Skip the register index.
         return true;
      };
      auto read_immediate = [&](std::span<const float> values) -> size_t {
         if (end - operand_index <= values.size())
            return 0;
         const uint32_t operand = word(operand_index);
         const auto components = values.size() == 1 ? D3D10_SB_OPERAND_1_COMPONENT : D3D10_SB_OPERAND_4_COMPONENT;
         if (DECODE_D3D10_SB_OPERAND_TYPE(operand) != D3D10_SB_OPERAND_TYPE_IMMEDIATE32 ||
            DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(operand) != components ||
            DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand) != D3D10_SB_OPERAND_INDEX_0D ||
            DECODE_IS_D3D10_SB_OPERAND_EXTENDED(operand))
            return 0;

         const size_t value_index = operand_index + 1;
         for (size_t j = 0; j < values.size(); ++j)
            if (word(value_index + j) != std::bit_cast<uint32_t>(values[j]))
               return 0;
         operand_index = value_index + values.size();
         return value_index * sizeof(uint32_t);
      };
      if (!read_register(true))
         continue;

      if (opcode == D3D10_SB_OPCODE_ADD)
      {
         const size_t bias = read_register(false) ? read_immediate(separate_bias_literal) : 0;
         if (bias && operand_index == end)
         {
            separate_valid &= separate_bias_offset == 0;
            separate_bias_offset = bias;
         }
      }
      else if (opcode == D3D10_SB_OPCODE_MUL)
      {
         size_t slice = 0;
         if (read_register(false))
         {
            slice = read_immediate(slice_literal);
            if (!slice)
            {
               const size_t scale = read_immediate(scale_literal);
               if (scale && operand_index == end)
               {
                  separate_valid &= separate_scale_offset == 0;
                  separate_scale_offset = scale;
               }
               continue;
            }
         }
         else
         {
            slice = read_immediate(slice_literal);
            if (!slice || !read_register(false))
               continue;
         }
         if (slice && operand_index == end)
         {
            valid = slice_offset == 0;
            slice_offset = slice;
         }
      }
      else if (read_register(false))
      {
         const size_t scale = read_immediate(scale_literal);
         const size_t bias = scale ? read_immediate(bias_literal) : 0;
         if (bias && operand_index == end)
         {
            valid = scale_offset == 0;
            scale_offset = scale;
            bias_offset = bias;
         }
      }
   }

   // Require one match for each instruction before modifying either.
   if (valid && slice_offset && scale_offset)
   {
      const float inv_last_slice = 1.f / float(upgraded_combined_lut_size - 1);
      const float uv_scale = float(upgraded_combined_lut_size) / float(upgraded_combined_lut_size - 1);
      const float uv_bias = -0.5f / float(upgraded_combined_lut_size - 1);
      const std::array scales{uv_scale, uv_scale};
      const std::array biases{uv_bias, uv_bias};
      std::memcpy(source_code + slice_offset, &inv_last_slice, sizeof(float));
      std::memcpy(source_code + scale_offset, scales.data(), sizeof(scales));
      std::memcpy(source_code + bias_offset, biases.data(), sizeof(biases));

      // "(uv - 0.5/size) * size/(size-1)" in the PQ branch
      if (separate_valid && separate_scale_offset && separate_bias_offset)
      {
         const float separate_bias = -0.5f / float(upgraded_combined_lut_size);
         const std::array separate_biases{separate_bias, separate_bias};
         std::memcpy(source_code + separate_scale_offset, scales.data(), sizeof(scales));
         std::memcpy(source_code + separate_bias_offset, separate_biases.data(), sizeof(separate_biases));
      }
   }
}

#if LUMA_USE_DXP
std::shared_ptr<const dxp::sm5::Recipe> LoadRecipe(const char* name)
{
   const auto path = System::Paths::GetGlobalRecipes() / "UE" / "SM5" / "PS" / name;
   std::ifstream file(path, std::ios::binary);
   if (!file)
   {
      Log::Warning("UE: missing {}", name);
      return {};
   }
   std::string text((std::istreambuf_iterator<char>(file)), {});
   auto recipe = dxp::sm5::Recipe::ParseFromText(text, name);
   if (!recipe)
   {
      Log::Warning("UE: {} failed to parse: {}", name, recipe.error());
      return {};
   }
   return std::make_shared<dxp::sm5::Recipe>(std::move(*recipe));
}
#endif

std::optional<LutBinding> FindCombinedLUTBinding(std::span<const uint8_t> code)
{
   if (code.size() % 4 != 0)
      return std::nullopt;
   const auto word = [&](size_t i) {
      uint32_t value = 0;
      std::memcpy(&value, code.data() + i * 4, sizeof(value));
      return value;
   };
   const size_t words = code.size() / 4;
   std::optional<uint32_t> tex3d_slot;
   uint32_t tex3d_count = 0;
   uint32_t tex2d_mask = 0;
   std::array<bool, 64> lut_uv_temp{};
   std::optional<uint32_t> tex2d_slot;
   uint32_t tex2d_match_count = 0;

   const auto matches_lut_scale = [](uint32_t v) {
      return v == 0x3f780000u || v == 0x3c800000u; // 31/32 or 0.5/32
   };
   const auto decode_temp = [&](size_t op_pos, size_t end, uint32_t& reg) {
      if (op_pos >= end)
         return false;
      const uint32_t op = word(op_pos);
      if (DECODE_D3D10_SB_OPERAND_TYPE(op) != D3D10_SB_OPERAND_TYPE_TEMP ||
         DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(op) != D3D10_SB_OPERAND_INDEX_1D ||
         DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, op) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
         return false;
      size_t idx = op_pos + 1;
      for (uint32_t cur = op; idx < end && DECODE_IS_D3D10_SB_OPERAND_EXTENDED(cur);)
         cur = word(idx++);
      if (idx >= end)
         return false;
      reg = word(idx);
      return true;
   };
   const auto decode_resource_slot = [&](size_t begin, size_t end, uint32_t& slot) {
      for (size_t j = begin; j + 1 < end; ++j)
      {
         const uint32_t op = word(j);
         if (DECODE_D3D10_SB_OPERAND_TYPE(op) != D3D10_SB_OPERAND_TYPE_RESOURCE)
            continue;
         size_t idx = j + 1;
         for (uint32_t cur = op; idx < end && DECODE_IS_D3D10_SB_OPERAND_EXTENDED(cur);)
            cur = word(idx++);
         if (idx < end && DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(op) == D3D10_SB_OPERAND_INDEX_1D &&
            DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, op) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
         {
            slot = word(idx);
            return true;
         }
      }
      return false;
   };

   for (size_t i = 0; i < words;)
   {
      const uint32_t token = word(i);
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            break;
         length = word(i + 1);
      }
      if (length == 0 || length > words - i)
         break;
      const size_t end = i + length;
      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE && length >= 3 && !DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token))
      {
         const auto dim = DECODE_D3D10_SB_RESOURCE_DIMENSION(token);
         const uint32_t slot = word(i + 2);
         if (dim == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D)
         {
            tex3d_slot = slot;
            ++tex3d_count;
         }
         else if (dim == D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D && slot < 32)
            tex2d_mask |= 1u << slot;
      }
      else if (opcode == D3D10_SB_OPCODE_MAD || opcode == D3D10_SB_OPCODE_ADD || opcode == D3D10_SB_OPCODE_MUL)
      {
         bool has_scale = false;
         for (size_t j = i + 1; j < end; ++j)
            has_scale |= matches_lut_scale(word(j));
         uint32_t dst = 0;
         if (has_scale && decode_temp(i + 1, end, dst) && dst < lut_uv_temp.size())
            lut_uv_temp[dst] = true;
      }
      else if (opcode == D3D10_SB_OPCODE_SAMPLE || opcode == D3D10_SB_OPCODE_SAMPLE_L || opcode == D3D10_SB_OPCODE_SAMPLE_B)
      {
         size_t op = i + 1;
         if (DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token))
            for (uint32_t cur = token; op < end && DECODE_IS_D3D10_SB_OPCODE_EXTENDED(cur);)
               cur = word(op++);
         uint32_t dst = 0;
         if (decode_temp(op, end, dst))
         {
            size_t coord_pos = op + 2;
            uint32_t coord_reg = 0;
            uint32_t slot = 0;
            if (decode_temp(coord_pos, end, coord_reg) && coord_reg < lut_uv_temp.size() && lut_uv_temp[coord_reg] &&
               decode_resource_slot(coord_pos + 1, end, slot) && slot < 32 && (tex2d_mask & (1u << slot)))
            {
               if (!tex2d_slot || *tex2d_slot != slot)
               {
                  tex2d_slot = slot;
                  ++tex2d_match_count;
               }
            }
         }
      }
      i = end;
   }
   if (tex3d_count == 1 && tex3d_slot)
      return LutBinding{*tex3d_slot, true};
   if (tex3d_count == 0 && tex2d_match_count == 1 && tex2d_slot)
      return LutBinding{*tex2d_slot, false};
   return std::nullopt;
}

bool ReferencesResourceSlotInCode(std::span<const uint8_t> code, uint32_t slot)
{
   if (code.size() % 4 != 0)
      return true;
   const auto word = [&](size_t i) {
      uint32_t value = 0;
      std::memcpy(&value, code.data() + i * 4, sizeof(value));
      return value;
   };
   const size_t words = code.size() / 4;
   for (size_t i = 0; i < words;)
   {
      const uint32_t token = word(i);
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            return true;
         length = word(i + 1);
      }
      if (length == 0 || length > words - i)
         return true;
      const bool is_decl = (opcode >= D3D10_SB_OPCODE_DCL_RESOURCE && opcode <= D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS) ||
         (opcode >= D3D11_SB_OPCODE_DCL_STREAM && opcode <= D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED);
      if (!is_decl && opcode != D3D10_SB_OPCODE_CUSTOMDATA)
      {
         for (size_t j = i + 1; j + 1 < i + length; ++j)
         {
            const uint32_t op = word(j);
            if (DECODE_D3D10_SB_OPERAND_TYPE(op) != D3D10_SB_OPERAND_TYPE_RESOURCE)
               continue;
            const uint32_t dims = DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(op);
            size_t idx = j + 1;
            for (uint32_t cur = op; idx < i + length && DECODE_IS_D3D10_SB_OPERAND_EXTENDED(cur);)
               cur = word(idx++);
            // SM5.1 resource operands are 2D: [id][register]; check the register index.
            if (dims == D3D10_SB_OPERAND_INDEX_2D && idx + 1 < i + length && word(idx + 1) == slot)
               return true;
            if (dims == D3D10_SB_OPERAND_INDEX_1D && idx < i + length && word(idx) == slot)
               return true;
         }
      }
      i += length;
   }
   return false;
}

#if LUMA_USE_DXP
std::optional<Shaders::Patching::PatchOutput> UpgradeTonemapperToSM51(std::span<const uint8_t> container, std::span<const uint8_t> code, uint32_t hash)
{
   const uint32_t luma_space = Resources::Bindings::GetOptions().d3d12_space;
   if (luma_space == 0)
      return std::nullopt;
   const std::optional<LutBinding> lut = FindCombinedLUTBinding(code);
   if (!lut)
   {
      if (!g_logged_sm51_fallback.exchange(true, std::memory_order_relaxed))
         Log::Warning("UE::Tonemap: could not identify combined LUT binding in 0x{:08X}; falling back to descriptor-table override", hash);
      return std::nullopt;
   }
   const std::vector<uint8_t> base_container = Shaders::Container::ReplaceProgramCode(container, code);
   if (base_container.empty())
      return std::nullopt;

   const std::string handle(CombineLUT::COMBINED_LUT_NAME);
   dxp::sm5::Recipe recipe;
   recipe.SetSm51Upgrade(dxp::sm5::model::Sm51Upgrade::Always);

   dxp::sm5::step::AddResourceStep add;
   add.name = "add_ue_combined_lut";
   add.required = true;
   add.textures.push_back(dxp::sm5::step::AddResourceStep::TextureDecl{
      .reverse_bind = true,
      .space = luma_space,
      .dimension = lut->is_3d ? dxp::sm5::model::ResourceDimension::Texture3D : dxp::sm5::model::ResourceDimension::Texture2D,
      .handle = handle,
   });
   recipe.AddStep(std::move(add));

   const auto add_sample_rule = [&](std::string name, dxp::sm5::model::Opcode opcode, bool has_extra_operand) {
      dxp::sm5::step::Rule rule;
      dxp::sm5::step::InstructionPattern match;
      match.opcode = opcode;
      match.operands.push_back({.any = true, .capture = "dst"});
      match.operands.push_back({.any = true, .capture = "coord"});
      match.operands.push_back({
         .type = dxp::sm5::model::OperandType::Resource,
         .indices = {dxp::sm5::step::OperandIndexPattern{.immediate_lo = lut->slot}},
         .capture = "res",
      });
      match.operands.push_back({.any = true, .capture = "smp"});
      if (has_extra_operand)
         match.operands.push_back({.any = true, .capture = "extra"});
      rule.match_patterns.push_back(std::move(match));

      dxp::sm5::step::EmitPattern emit;
      emit.opcode = opcode;
      emit.operands.push_back({.capture = "dst"});
      emit.operands.push_back({.capture = "coord"});
      emit.operands.push_back({
         .type = dxp::sm5::model::OperandType::Resource,
         .handle = dxp::sm5::step::OperandPattern::Handle{.name = handle},
         .capture = "res",
      });
      emit.operands.push_back({.capture = "smp"});
      if (has_extra_operand)
         emit.operands.push_back({.capture = "extra"});
      rule.emit_patterns.push_back(std::move(emit));

      recipe.AddStep(dxp::sm5::step::ApplyRuleStep(std::move(name), false, dxp::sm5::step::RewriteKind::Replace, std::nullopt, std::move(rule), dxp::sm5::step::MatchKind::MatchAll));
   };
   add_sample_rule("redirect_lut_sample", dxp::sm5::model::Opcode::Sample, false);
   add_sample_rule("redirect_lut_sample_l", dxp::sm5::model::Opcode::SampleL, true);
   add_sample_rule("redirect_lut_sample_b", dxp::sm5::model::Opcode::SampleB, true);

   std::expected<dxp::RecipeReport, std::string> report;
   try
   {
      report = recipe.Execute(base_container);
   }
   catch (const std::exception& ex)
   {
      Log::Warning("UE::Tonemap: SM5.1 upgrade exception on 0x{:08X}: {}", hash, ex.what());
      return std::nullopt;
   }
   if (!report || !report->modified || report->output_bytes.empty())
   {
      Log::Warning("UE::Tonemap: SM5.1 upgrade failed on 0x{:08X}: {}", hash, report ? "not modified" : report.error());
      return std::nullopt;
   }
   const auto program = Shaders::Container::GetProgram(report->output_bytes);
   const auto out_code = Shaders::Container::GetProgramCode(report->output_bytes);
   const auto binding_it = report->new_bindings.find(handle);
   if (!program || program->major != 5 || program->minor != 1 || out_code.empty() || binding_it == report->new_bindings.end())
   {
      Log::Warning("UE::Tonemap: SM5.1 upgrade output invalid for 0x{:08X}", hash);
      return std::nullopt;
   }
   if (ReferencesResourceSlotInCode(out_code, lut->slot))
   {
      Log::Warning("UE::Tonemap: 0x{:08X} still references t{} space0 after SM5.1 redirect; falling back", hash, lut->slot);
      return std::nullopt;
   }

   Shaders::Patching::PatchOutput out;
   out.bytecode = std::move(report->output_bytes);
   out.full_container = true;
   out.bindings.push_back({handle, "texture", binding_it->second.register_index, binding_it->second.space});
   g_sm51_upgraded_tonemappers.fetch_add(1, std::memory_order_relaxed);
   if (!g_logged_sm51_upgrade.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::Tonemap: upgraded SM5.0 tonemapper 0x{:08X} to SM5.1 ({} t{} space{} -> {} t{} space{})",
         hash, lut->is_3d ? "Texture3D" : "Texture2D", lut->slot, 0, handle, binding_it->second.register_index, binding_it->second.space);
   return out;
}
#endif

std::vector<uint8_t> ApplyRecipes(const Options& options, bool tone, std::span<const uint8_t> container, std::span<const uint8_t> code)
{
#if LUMA_USE_DXP
   std::vector<uint8_t> patched;
   auto execute = [&](const auto& recipe) {
      if (!recipe)
         return;
      auto report = recipe->Execute(patched.empty() ? container : std::span<const uint8_t>(patched));
      if (!report)
      {
         Log::Warning("UE: manual recipe failed: {}", report.error());
         return;
      }
      if (report->modified && !report->output_bytes.empty())
         patched = std::move(report->output_bytes);
   };
   if (HasUpgrade(options.lut.upgrades, Upgrades::FixEarlyLog))
   {
      static const auto early = LoadRecipe("UE4_EarlyLogFix.recipe.yml");
      execute(early);
   }
   if (tone && options.soften)
   {
      static const auto soft = LoadRecipe("UE_HighlightsSoftening.recipe.yml");
      execute(soft);
   }
   if (!patched.empty())
   {
      auto result = Shaders::Container::GetProgramCode(patched);
      if (!result.empty())
         return {result.begin(), result.end()};
   }
#else
   (void)options;
   (void)tone;
   (void)container;
#endif
   return {code.begin(), code.end()};
}

bool UsesChain(const State& state, const Call& call)
{
   if (!state.upgraded_tonemap_active)
      return false;
   ID3D11ShaderResourceView* inputs[16]{};
   if (call.dispatch)
      call.context->CSGetShaderResources(0, 16, inputs);
   else
      call.context->PSGetShaderResources(0, 16, inputs);
   bool used = false;
   for (auto* view : inputs)
   {
      if (!view)
         continue;
      ComPtr<ID3D11Resource> resource;
      view->GetResource(&resource);
      used |= state.outputs.contains(resource.Get());
      view->Release();
   }
   return used;
}

void TrackOutput(State& state, const Call& call)
{
   ComPtr<ID3D11Resource> resource;
   if (call.dispatch)
   {
      ComPtr<ID3D11UnorderedAccessView> output;
      call.context->CSGetUnorderedAccessViews(0, 1, &output);
      if (output)
         output->GetResource(&resource);
   }
   else
   {
      ComPtr<ID3D11RenderTargetView> output;
      call.context->OMGetRenderTargets(1, &output, nullptr);
      if (output)
         output->GetResource(&resource);
   }
   if (resource)
      state.outputs.insert(resource.Get());
}

bool UsesChainD3D12(const State& state, const Game::D3D12::Call& call)
{
   if (!state.upgraded_tonemap_active)
      return false;
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   const Shaders::Database::D3D12::Pipeline* const tracked = Shaders::Variants::D3D12::GetBoundPipeline(call.command_list).tracked;
   const Shaders::Database::Shader* const shader = tracked ? tracked->shaders[size_t(stage)] : nullptr;
   for (UINT slot = 0; slot < 16; ++slot)
   {
      if (shader && !shader->declared.HasSRV(slot))
         continue;
      if (const auto srv = Resources::Database::D3D12::FindBoundSRV(call.command_list, stage, slot); srv && srv->resource && state.outputs.contains(srv->resource.Get()))
         return true;
   }
   return false;
}

void TrackOutputD3D12(State& state, const Game::D3D12::Call& call)
{
   const ComPtr<ID3D12Resource> resource = call.dispatch ? Resources::Database::D3D12::FindBoundUAV(call.command_list, ShaderStage::Compute, 0)
                                                         : Resources::Database::D3D12::FindBoundRTV(call.command_list, 0);
   if (resource)
      state.outputs.insert(resource.Get());
}

std::optional<std::string> RequiresHDR()
{
   if (!Display::DisplayMode::IsHdr())
      return "Requires HDR";
   return {};
}
} // namespace

// UE 4.0-4.7
bool IsLegacyTonemapShader(const void* code, size_t size)
{
   if (!code || size % 4 != 0)
      return false;

   auto word = [&](size_t i) { uint32_t v; std::memcpy(&v, static_cast<const uint8_t*>(code) + i * 4, 4); return v; };
   bool has_volume = false, has_flattened_lut = false, samples_texture = false;
   bool has_curve = false, has_scale = false, has_offset = false, has_srgb = false;
   for (size_t i = 0, words = size / 4; i < words;)
   {
      const auto token = word(i);
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            return false;
         length = word(i + 1);
      }
      if (length == 0 || length > words - i)
         return false;

      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE)
         has_volume |= DECODE_D3D10_SB_RESOURCE_DIMENSION(token) == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D;
      samples_texture |= opcode == D3D10_SB_OPCODE_SAMPLE || opcode == D3D10_SB_OPCODE_SAMPLE_B || opcode == D3D10_SB_OPCODE_SAMPLE_L;
      has_curve |= opcode == D3D11_SB_OPCODE_RCP;
      if (opcode == D3D10_SB_OPCODE_DIV)
         for (size_t j = i + 1; j < i + length; ++j)
            has_curve |= word(j) == std::bit_cast<uint32_t>(1.0f);

      if (opcode == D3D10_SB_OPCODE_MAD || opcode == D3D10_SB_OPCODE_MUL || opcode == D3D10_SB_OPCODE_ADD)
      {
         for (size_t j = i + 1; j < i + length; ++j)
         {
            const uint32_t operand = word(j);
            has_scale |= operand == std::bit_cast<uint32_t>(15.0f / 16.0f);
            has_offset |= operand == std::bit_cast<uint32_t>(0.5f / 16.0f);
            has_flattened_lut |= operand == std::bit_cast<uint32_t>(14.9999f);
            has_srgb |= operand == std::bit_cast<uint32_t>(12.92f);
         }
      }
      i += length;
   }

   // UE 4.0-4.7 evaluates the film curve before sRGB and a 16-step grading LUT.
   return (has_volume || has_flattened_lut) && samples_texture && has_curve && has_scale && has_offset && has_srgb;
}

// UE 4.8+
bool IsModernTonemapShader(const void* code, size_t size)
{
   if (!code || size % 4 != 0)
      return false;

   auto word = [&](size_t i) { uint32_t v; std::memcpy(&v, static_cast<const uint8_t*>(code) + i * 4, 4); return v; };
   bool has_volume = false, reads_shaper = false, reads_max = false;
   uint32_t lut_mapping_mask = 0;
   for (size_t i = 0, words = size / 4; i < words;)
   {
      const auto token = word(i);
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            return false;
         length = word(i + 1);
      }
      if (length == 0 || length > words - i)
         return false;
      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE)
         has_volume |= DECODE_D3D10_SB_RESOURCE_DIMENSION(token) == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D;
      if (has_volume && opcode != D3D10_SB_OPCODE_CUSTOMDATA)
      {
         // UE 5.8-5.9 FTonemapParameters. Gamma-only permutations don't read the LUT.
         VisitCb0Reads(word, i + 1, i + length, [&](uint32_t reg, uint32_t mask) {
            if (reg == 9)
               reads_shaper |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_Z) != 0; // LUTShaper
            if (reg == 62)
               reads_max |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_Z) != 0; // LUTMax
            if (reg == 63)
               lut_mapping_mask |= mask; // LUTScale (y), LUTOffset (z)
         });
      }
      i += length;
   }

   constexpr uint32_t scale_and_offset = D3D10_SB_OPERAND_4_COMPONENT_MASK_Y | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
   return has_volume && reads_shaper && reads_max && (lut_mapping_mask & scale_and_offset) == scale_and_offset;
}

std::optional<Permutation> DeterminePermutationFromBytecode(uint16_t version, const void* code, size_t size, Layout layout)
{
   // UE3 tonemappers are decoded directly in UE3HDR.cpp from its local DetectUE3PostProcess result.
   (void)layout;
   if (!Permutation{version}.IsLegacyUE4() || !code || size % 4 != 0)
      return std::nullopt;
   const auto word = [&](size_t i) { uint32_t v; std::memcpy(&v, static_cast<const uint8_t*>(code) + i * 4, 4); return v; };
   std::array<uint32_t, 64> reads{};
   uint32_t textures_2d = 0, textures_3d = 0, input1_mask = 0;
   bool fringe = false, srgb = false, slice = false, quantization = false;
   for (size_t i = 0, words = size / 4; i < words;)
   {
      const auto token = word(i);
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            return std::nullopt;
         length = word(i + 1);
         if (length < 2 || length > words - i)
            return std::nullopt;
         i += length;
         continue;
      }
      if (length == 0 || length > words - i)
         return std::nullopt;
      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE)
      {
         if (length < 4 || DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token) || word(i + 2) >= 16)
            return std::nullopt;
         const auto dimension = DECODE_D3D10_SB_RESOURCE_DIMENSION(token);
         if (dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D)
            textures_2d |= 1u << word(i + 2);
         else if (dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D)
            textures_3d |= 1u << word(i + 2);
         else
            return std::nullopt;
      }
      else if (opcode == D3D10_SB_OPCODE_DCL_INPUT_PS && length == 3)
      {
         if (word(i + 2) == 1)
            input1_mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(word(i + 1));
         fringe |= word(i + 2) == 3;
      }
      else if (opcode != D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER)
      {
         VisitCb0Reads(word, i + 1, i + length, [&](uint32_t reg, uint32_t mask) {
            if (reg < reads.size())
               reads[reg] |= mask;
         });
         for (size_t j = i + 1; j < i + length; ++j)
         {
            srgb |= word(j) == std::bit_cast<uint32_t>(12.92f);
            slice |= word(j) == std::bit_cast<uint32_t>(14.9999f);
            quantization |= word(j) == std::bit_cast<uint32_t>(1.0f / 256.0f);
         }
      }
      i += length;
   }
   constexpr uint32_t x = D3D10_SB_OPERAND_4_COMPONENT_MASK_X;
   constexpr uint32_t y = D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
   constexpr uint32_t z = D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
   constexpr uint32_t w = D3D10_SB_OPERAND_4_COMPONENT_MASK_W;
   constexpr uint32_t rgb = x | y | z;
   // Require the film shoulder, scene tint and gamma adjustment together.
   // Gamma-only passes and LUT builders don't use this interface.
   if (!srgb || !reads[22] || !reads[23] || !(reads[18] & y) || !(reads[27] & rgb))
      return std::nullopt;
   Permutation p{version};
   const auto vignette_reg = version < 403 ? 31 : 30;
   const auto grain_reg = version < 403 ? 33 : 32;
   if ((reads[19] | reads[20]) & rgb)
      p.features |= ColorMatrix;
   if (reads[24] & rgb)
      p.features |= ShadowTint;
   if (reads[19] & w)
      p.features |= Contrast;
   if (reads[grain_reg] & z)
      p.features |= GrainJitter;
   if (reads[grain_reg] & (x | y))
      p.features |= GrainIntensity;
   if (quantization)
      p.features |= GrainQuantization;
   if (reads[28] & rgb)
      p.features |= Bloom;
   if (reads[vignette_reg] & w)
      p.features |= Vignette;
   if (reads[vignette_reg] & rgb)
      p.features |= ColoredVignette;
   if (fringe)
      p.features |= Fringe;
   const bool grading = textures_3d != 0 || slice;
   if (grading && version >= 405)
      p.features |= Grading;
   if (!grading && version < 405)
      return std::nullopt;
   p.volume_lut = !grading || textures_3d != 0;
   p.vertex_exposure = (input1_mask & x) != 0;
   const unsigned expected_2d = 1 + ((p.features & Bloom) ? 2 : 0) + (grading && !p.volume_lut ? 1 : 0);
   if (textures_2d != (1u << expected_2d) - 1 && textures_3d == 0)
      return std::nullopt;
   if (unsigned(std::popcount(textures_2d)) != expected_2d || unsigned(std::popcount(textures_3d)) != unsigned(grading && p.volume_lut))
      return std::nullopt;
   if (!p.IsValid())
      return std::nullopt;
   bool compiled = false;
   ForEachPermutation(version, [&](const Permutation& candidate) { compiled |= candidate.Key() == p.Key(); });
   return compiled ? std::optional{p} : std::nullopt;
}

uint64_t RegisterTonemapShader(const Permutation& permutation, std::string_view game_define)
{
   const auto defines = permutation.Defines();
   return RegisterShader(permutation.Key(), permutation.IsUE3() ? "UE3/Luma_Tonemap_UE3.hlsl" : "UE/Luma_Tonemap_UE4_Legacy.hlsl", "main", false, {defines.begin(), defines.end()}, game_define);
}

void Register()
{
   Resources::Database::RegisterRuntimeTexture(CombineLUT::COMBINED_LUT_NAME);
   Shaders::Patching::UseGlobalRecipe(CLAMP);
   static constexpr Settings::Compatibility::Rule rules[] = {
      {.id = "ue.clamp", .setting = SETTING, .check = &RequiresHDR},
      {.id = "ue.clamp.enabled", .setting = SETTING, .option = 1, .check = &RequiresHDR, .fallback = 0}};
   Settings::Compatibility::Register(rules);
}

std::optional<std::vector<uint8_t>> Patch(const Options& options, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container)
{
   if ((stage != ShaderStage::Pixel && stage != ShaderStage::Compute) || options.lut.version < 408 || code.empty())
      return {};
   if (const auto program = Shaders::Container::GetProgram(container); !program || program->dxil || (program->major == 5 && program->minor == 1))
      return {};
   const auto match = CombineLUT::Detect(options.lut, stage, code);
   const bool tone = IsTone(options.lut.version, code);
   if (!match.builder && !tone)
      return {};
   if (!options.enabled && !match.builder && options.lut.upgrades == Upgrades::None)
      return {};
   auto result = ApplyRecipes(options, tone && options.enabled, container, code);
   const auto flags = options.lut.upgrades;
   if (HasUpgrade(flags, Upgrades::FixOutputScale))
   {
      if (tone)
         Replace(result, Triple(1.05f), Triple(1.f));
      else
         for (auto bits : {0x3f73cf3eu, 0x3f73cf3du})
            Replace(result, Triple(std::bit_cast<float>(bits)), Triple(1.f));
   }
   auto* bytes = reinterpret_cast<std::byte*>(result.data());
   if (HasUpgrade(flags, Upgrades::ExtendLogRange) && !PatchCombinedLUTLogRange(bytes, result.size(), CombineLUT::GetLogRange(flags), tone))
      Log::Warning("UE: unexpected LUT log mapping at 0x{:08X}", hash);
   if (HasUpgrade(flags, Upgrades::ImprovePrecision) && !CombineLUT::IsShaderLUTSizeVariable(options.lut.version))
   {
      const auto n = CombineLUT::GetLUTSize(flags);
      if (tone)
      {
         for (const auto& pattern : {SCALE_A, SCALE_B})
         {
            auto updated = pattern;
            for (auto& token : updated)
            {
               if (token == 0x3f780000)
                  token = std::bit_cast<uint32_t>(float(n - 1) / float(n));
               else if (token == 0x3c800000)
                  token = std::bit_cast<uint32_t>(0.5f / float(n));
            }
            Replace(result, pattern, updated);
         }
      }
      else if (!match.permutation || match.permutation->dimensions == CombineLUT::Dimensions::Volume3D)
         PatchRaster(bytes, result.size(), n);
   }
   Replace(result, Triple(std::bit_cast<float>(0x38800006u)), Triple(0.f));
   Replace(result, BT601_A, BT709);
   Replace(result, BT601_B, BT709);
   if (tone && options.enabled && options.patch_cas)
   {
      size_t size = result.size();
      if (auto cas = PatchCas(bytes, size))
      {
         result.resize(size);
         std::memcpy(result.data(), cas.get(), size);
      }
   }
   if (std::ranges::equal(code, result))
      return {};
   g_patched_shaders.fetch_add(1, std::memory_order_relaxed);
   if (!g_logged_patched.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::Tonemap: patched {} shader 0x{:08X} (upgrades=0x{:X})", tone ? "tonemap" : "LUT builder", hash, uint32_t(flags));
   return result;
}

std::optional<Shaders::Patching::PatchOutput> PatchForApi(const Options& options, Api api, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container)
{
   std::optional<std::vector<uint8_t>> patched = Patch(options, stage, hash, code, container);
#if LUMA_USE_DXP
   if (api == Api::D3D12 && options.enabled && options.lut.enabled && options.lut.version >= 408 &&
      (stage == ShaderStage::Pixel || stage == ShaderStage::Compute) && IsTone(options.lut.version, code))
   {
      if (const auto program = Shaders::Container::GetProgram(container); program && !program->dxil && program->major == 5 && program->minor == 0)
      {
         const std::span<const uint8_t> effective = patched ? std::span<const uint8_t>(*patched) : code;
         if (std::optional<Shaders::Patching::PatchOutput> upgraded = UpgradeTonemapperToSM51(container, effective, hash))
            return upgraded;
      }
   }
#else
   (void)api;
#endif
   if (!patched)
      return std::nullopt;
   return Shaders::Patching::PatchOutput{.bytecode = std::move(*patched), .full_container = false};
}

void Track(State& state, const Options& options, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code)
{
   if (options.lut.version < 400 || (!options.enabled && !options.after_tonemap && !options.after_tonemap_d3d12 && (!options.lut.enabled || options.lut.version <= 407)))
      return;
   uint64_t replacement = 0;
   if (options.lut.version <= 407)
   {
      if (stage != ShaderStage::Pixel)
         return;
      const auto p = DeterminePermutationFromBytecode(options.lut.version, code.data(), code.size(), options.lut.GetLayout());
      if (!p)
         return;
      if (options.enabled)
         replacement = RegisterTonemapShader(*p, options.lut.game_define);
   }
   else if (!IsTone(options.lut.version, code))
      return;
   bool inserted = false;
   {
      std::scoped_lock lock(state.mutex);
      inserted = state.tonemappers.emplace(hash, replacement).second;
   }
   if (inserted)
   {
      Resources::Chains::AddSeed(hash, {.rtv_slots = {0}, .uav_slots = {0}, .mode = Resources::Chains::Mode::DirectAndIndirect});
      g_tracked_tonemappers.fetch_add(1, std::memory_order_relaxed);
      if (!g_logged_tracked.exchange(true, std::memory_order_relaxed))
         Log::Info("UE::Tonemap: tracked tonemapper 0x{:08X} (UE {}, {})", hash, options.lut.version, replacement ? "replacement" : "LUT-bound");
   }
}

Game::DrawResult DrawPass(State& state, CombineLUT::State* lut, const Options& options, const Call& call)
{
   std::scoped_lock lock(state.mutex);
   auto it = state.tonemappers.find(call.hashes[size_t(call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel)]);
   if (it == state.tonemappers.end())
   {
      if (UsesChain(state, call))
         TrackOutput(state, call);
      return Game::DrawResult::None;
   }
   auto result = Game::DrawResult::None;
   if (it->second)
      result = ReplacePixelShader(call, it->second);
   else if (lut && options.lut.version >= 408)
   {
      Draw::D3D11::StateStack saved{.mask = call.dispatch ? Draw::COMPUTE : Draw::FULL_GRAPHICS};
      Draw::D3D11::Save(call.context, saved);
      if (CombineLUT::Bind(*lut, options.lut, call))
      {
         Draw::RunOriginal(call);
         Draw::D3D11::Restore(call.context, saved);
         result = Game::DrawResult::Replaced;
      }
   }
   const bool upgraded = result == Game::DrawResult::Replaced;
   if (options.after_tonemap && Effects::FG::ShouldGenerate())
   {
      if (result == Game::DrawResult::None)
      {
         Draw::RunOriginal(call);
         result = Game::DrawResult::Replaced;
      }
      options.after_tonemap(call);
   }
   if (upgraded)
   {
      state.upgraded_tonemap_active = true;
      TrackOutput(state, call);
      if (!g_logged_active.exchange(true, std::memory_order_relaxed))
         Log::Info("UE::Tonemap: upgraded tonemap pass active");
   }
   return result;
}

Game::DrawResult DrawPass(State& state, CombineLUT::State* lut, const Options& options, const Game::D3D12::Call& call)
{
   if (!call.command_list || call.command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
      return Game::DrawResult::None;
   std::scoped_lock lock(state.mutex);
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   auto it = state.tonemappers.find(call.hashes[size_t(stage)]);
   if (it == state.tonemappers.end())
   {
      if (UsesChainD3D12(state, call))
         TrackOutputD3D12(state, call);
      return Game::DrawResult::None;
   }
   static const std::optional<uint32_t> LUT_ENTRY = Resources::Database::Find(CombineLUT::COMBINED_LUT);
   const Shaders::Variants::D3D12::BoundPipeline bp = Shaders::Variants::D3D12::GetBoundPipeline(call.command_list);
   const bool sm51_lut = bp.built && LUT_ENTRY && std::ranges::contains(bp.built->entries, *LUT_ENTRY);
   auto result = Game::DrawResult::None;
   bool upgraded = false;
   if (lut && options.lut.version >= 408)
   {
      if (sm51_lut)
      {
         if (CombineLUT::Bind(*lut, options.lut, call, true))
            upgraded = true;
         else
            Shaders::Variants::UseOriginal(call.command_list);
      }
      else if (CombineLUT::Bind(*lut, options.lut, call, false))
      {
         Draw::RunOriginal(call);
         Resources::Database::D3D12::RestoreListState(call.command_list);
         Shaders::Variants::D3D12::RestorePipeline(call.command_list);
         result = Game::DrawResult::Replaced;
         upgraded = true;
      }
   }
   if (options.after_tonemap_d3d12 && Effects::FG::ShouldGenerate())
   {
      if (result == Game::DrawResult::None)
      {
         if (upgraded && sm51_lut && bp.built &&
            !Resources::Database::D3D12::BindRequested(call.command_list, bp.built->compute, bp.built->entries, {}, bp.built->table))
         {
            Shaders::Variants::UseOriginal(call.command_list);
            upgraded = false;
         }
         Draw::RunOriginal(call);
         result = Game::DrawResult::Replaced;
      }
      options.after_tonemap_d3d12(call);
   }
   if (upgraded)
   {
      state.upgraded_tonemap_active = true;
      TrackOutputD3D12(state, call);
      if (!g_logged_active.exchange(true, std::memory_order_relaxed))
         Log::Info("UE::Tonemap: upgraded tonemap pass active (D3D12, {})", sm51_lut ? "space100" : "override");
   }
   return result;
}

void Gate(State& state, const Call& call)
{
   if (!call.draw || !call.variant_stages.Has(ShaderStage::Pixel))
      return;
   const auto* bound = Shaders::Variants::D3D11::GetBoundShaders(call.context);
   if (!bound || bound->sources[size_t(ShaderStage::Pixel)] != Shaders::Variants::Source::Patch)
      return;
   const auto store = Shaders::GetStore(call.device);
   if (!store)
      return;
   {
      std::scoped_lock lock(store->patching.patches_mutex);
      const auto it = store->patching.patches.find(call.hashes[size_t(ShaderStage::Pixel)]);
      if (it == store->patching.patches.end() || it->second.recipes.size() != 1 || it->second.recipes.front() != CLAMP)
         return;
   }
   std::scoped_lock lock(state.mutex);
   if (!Display::DisplayMode::IsHdr() || !UsesChain(state, call))
      Shaders::Variants::UseOriginal(call.context, ShaderStage::Pixel);
}

void Gate(State& state, const Game::D3D12::Call& call)
{
   if (!call.draw || !call.variant_stages.Has(ShaderStage::Pixel))
      return;
   const auto* bound = Shaders::Variants::D3D12::GetBound(call.command_list);
   if (!bound || bound->sources[size_t(ShaderStage::Pixel)] != Shaders::Variants::Source::Patch)
      return;
   const auto store = Shaders::GetStore(call.device);
   if (!store)
      return;
   {
      std::scoped_lock lock(store->patching.patches_mutex);
      const auto it = store->patching.patches.find(call.hashes[size_t(ShaderStage::Pixel)]);
      if (it == store->patching.patches.end() || it->second.recipes.size() != 1 || it->second.recipes.front() != CLAMP)
         return;
   }
   std::scoped_lock lock(state.mutex);
   if (!Display::DisplayMode::IsHdr() || !UsesChainD3D12(state, call))
      Shaders::Variants::UseOriginal(call.command_list);
}

void Present(State& state)
{
   const bool hdr = Display::DisplayMode::IsHdr();
   bool entered_hdr;
   {
      std::scoped_lock lock(state.mutex);
      g_active.store(state.upgraded_tonemap_active, std::memory_order_relaxed);
      state.outputs.clear();
      state.upgraded_tonemap_active = false;
      entered_hdr = hdr && !state.hdr;
      state.hdr = hdr;
   }
   // A recipe chain created before swapchain initialization may have excluded the HDR-only clamp.
   if (entered_hdr)
      Shaders::Patching::Reload();
}

std::string GetStatus()
{
   const uint32_t tracked = g_tracked_tonemappers.load(std::memory_order_relaxed);
   const uint32_t patched = g_patched_shaders.load(std::memory_order_relaxed);
   const uint32_t sm51 = g_sm51_upgraded_tonemappers.load(std::memory_order_relaxed);
   const char* phase = g_active.load(std::memory_order_relaxed) ? "Active" : (tracked > 0 ? "Tracked" : "Waiting");
   return std::format("{} (shaders={}, patched={}, sm51={})", phase, tracked, patched, sm51);
}
} // namespace Tonemap
} // namespace UE
} // namespace Engine
} // namespace Luma
