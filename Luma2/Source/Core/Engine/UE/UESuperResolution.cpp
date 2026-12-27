#include "Engine/UE/SuperResolution.hpp"

#include "Engine/UE/ConsoleManager.hpp"
#include "Engine/UE/Resolution.hpp"
#include "Engine/UE/ShaderHelpers.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "System/MemoryScan.hpp"
#include "Utils/Hash.hpp"
#include "../../../../../Source/External/WDK/includes/d3d11TokenizedProgramFormat.hpp"

#include <atomic>
#include <cmath>
#include <format>
#include <set>

namespace Luma {
namespace Engine {
namespace UE {
namespace SuperResolution {

using Call = Game::D3D11::Call;
using Microsoft::WRL::ComPtr;
namespace DB = Resources::Database;

namespace {

// Constants
constexpr std::string_view MOTION = "UE/Luma_MotionVec_UE4_Decode.hlsl";
constexpr auto PS = Utils::Hash::Name("UE_MotionPS");
constexpr auto CS = Utils::Hash::Name("UE_MotionCS");
constexpr uint64_t UE_VELOCITY = Utils::Hash::Name("ue_velocity");
constexpr uint64_t UE_SR_COLOR = Utils::Hash::Name("ue_sr_color");
constexpr uint64_t UE_SR_DEPTH = Utils::Hash::Name("ue_sr_depth");

// Types
union word_t
{
   float f;
   int32_t i;
   uint32_t u;
   std::byte b[4];
};

struct Inputs
{
   ComPtr<ID3D11ShaderResourceView> depth, velocity;
   ComPtr<ID3D11Texture2D> color, target;
   ComPtr<ID3D11RenderTargetView> target_rtv;
   D3D11_TEXTURE2D_DESC source_desc{}, output_desc{};
   uint2 depth_size{}, velocity_size{};
};

struct InputsD3D12
{
   ComPtr<ID3D12Resource> depth;
   ComPtr<ID3D12Resource> velocity;
   ComPtr<ID3D12Resource> color;
   ComPtr<ID3D12Resource> target;
   D3D12_RESOURCE_DESC source_desc{}, output_desc{};
   uint2 depth_size{}, velocity_size{};
};

struct ViewportRect
{
   uint2 origin{};
   uint2 size{};
};

struct SRPlan
{
   bool valid = false;
   bool early_scaling = false;
   uint2 output_size{};
};

// State
std::atomic<uint32_t> g_tracked_candidates = 0;
std::atomic<bool> g_active = false;
std::atomic<bool> g_logged_active = false;
std::atomic<bool> g_after_tonemap = false;
std::atomic<bool> g_early_scaling_status = false;

// Helpers
bool SizeMatchesPadded(uint2 a, uint2 b)
{
   if (!a.x || !a.y || !b.x || !b.y)
      return false;
   return std::abs(int64_t(a.x) - int64_t(b.x)) <= 4 && std::abs(int64_t(a.y) - int64_t(b.y)) <= 4;
}

// `viewport`: origin and size. A letterboxed upscale scales into its viewport, which a 1:1 copy can't replace.
bool IsWholeTarget(const Math::float4& viewport, uint2 target)
{
   return viewport.x >= 0.f && viewport.x < 1.f && viewport.y >= 0.f && viewport.y < 1.f &&
      SizeMatchesPadded({UINT(std::max(viewport.z, 0.f) + 0.5f), UINT(std::max(viewport.w, 0.f) + 0.5f)}, target);
}

bool IsFullscreenDraw(const Game::D3D11::DrawCall* draw)
{
   if (!draw)
      return false;
   return (draw->vertex_or_index_count == 3 || draw->vertex_or_index_count == 4 || draw->vertex_or_index_count == 6) &&
      draw->instance_count <= 1;
}

bool IsFullscreenDraw(const Game::D3D12::DrawCall* draw)
{
   if (!draw)
      return false;
   return (draw->vertex_or_index_count == 3 || draw->vertex_or_index_count == 4 || draw->vertex_or_index_count == 6) &&
      draw->instance_count <= 1;
}

SRPlan PlanSROutput(uint2 render, uint2 output, uint2 native_out, bool is_dispatch, uint2 src_size, uint2 dst_size, uint32_t dispatch_x, uint32_t dispatch_y)
{
   if (!render.x || !render.y || !output.x || !output.y || !native_out.x || !native_out.y)
      return {};
   const auto early_output_size = [&]() -> uint2 {
      if (dst_size.x && dst_size.y && !SizeMatchesPadded(native_out, dst_size))
      {
         const float sx = float(output.x) / float(dst_size.x);
         const float sy = float(output.y) / float(dst_size.y);
         return {
            std::min(output.x, std::max(1u, UINT(std::lround(float(native_out.x) * sx)))),
            std::min(output.y, std::max(1u, UINT(std::lround(float(native_out.y) * sy)))),
         };
      }
      return output;
   };
   const bool render_below_output = render.x + 4 < output.x && render.y + 4 < output.y;
   // Under DRS/TAAU with compute shaders, UE pools both src and dst at full output resolution while render < output.
   if (is_dispatch && render_below_output && SizeMatchesPadded(src_size, dst_size) && SizeMatchesPadded(dst_size, output))
   {
      const bool dispatch_covers_output = dispatch_x * 8 + 4 >= output.x && dispatch_y * 8 + 4 >= output.y;
      const bool taau_on = Console::Get<int32_t>(L"r.TemporalAA.Upsampling").value_or(0) != 0;
      if (dispatch_covers_output || taau_on)
         return {.valid = true, .early_scaling = false, .output_size = output};
      return {.valid = true, .early_scaling = true, .output_size = early_output_size()};
   }
   if (render_below_output && SizeMatchesPadded(native_out, output))
      return {.valid = true, .early_scaling = false, .output_size = output};
   if (render_below_output && SizeMatchesPadded(native_out, render))
      return {.valid = true, .early_scaling = true, .output_size = early_output_size()};
   if (SizeMatchesPadded(native_out, render))
      return {.valid = true, .early_scaling = false, .output_size = render};
   if (SizeMatchesPadded(native_out, output))
      return {.valid = true, .early_scaling = false, .output_size = output};
   return {};
}

// ViewportsOnly expands the later passes' viewports over their targets: SR fills the TAA's
bool FillsTarget()
{
   return Resources::Scaling::GetOptions().mode == Resources::Scaling::Mode::ViewportsOnly;
}

template <typename Call, typename Pass>
Effects::SR::DrawOverrides RunPreSR(std::optional<Effects::SR::DrawOverrides> (*hook)(const Call&, const Pass&), const Call& call, const Pass& pass)
{
   Effects::SR::DrawOverrides overrides;
   if (hook)
      overrides = hook(call, pass).value_or(overrides);
   overrides.output_size = overrides.output_size.value_or(pass.output_size);
   overrides.render_size = overrides.render_size.value_or(pass.render_size);
   return overrides;
}

uint32_t* FindLargestCBufferDeclaration(const uint32_t* code_u32, const size_t size_u32)
{
   uint32_t offset = 0;
   size_t max_cbuffer_size = 0;
   size_t instruction_count = 0;
   bool found_first_dcl_cbuffer = false;
   uint32_t* max_cbuffer_declaration = nullptr;
   while (offset < size_u32)
   {
      if (instruction_count > 16 && !found_first_dcl_cbuffer)
         break; // bail out if we reached too far without finding any cbuffer declarations
      const uint32_t token = code_u32[offset];
      const uint32_t opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      uint32_t len = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      len = len == 0 ? 1 : len;

      if (opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER)
      {
         if (size_u32 - offset < 4) return nullptr;
         found_first_dcl_cbuffer = true;
         // operand 0 is the cbuffer index
         const uint32_t* operand_start = code_u32 + offset + 1;
         const uint32_t buffer_size = operand_start[2];
         if (buffer_size > max_cbuffer_size)
         {
            max_cbuffer_size = buffer_size;
            max_cbuffer_declaration = const_cast<uint32_t*>(code_u32 + offset);
         }
      }
      else
      {
         if (found_first_dcl_cbuffer)
            break; // we scanned all cbuffer declarations
      }
      instruction_count++;
      offset += len;
   }
   return max_cbuffer_declaration;
}

struct TaaFeatures
{
   float confidence = 0.0f;
   size_t min_max_4ch_count = 0;
   bool has_ycocg = false;
   bool has_bicubic = false;
   bool has_hdr_tone = false;
};

TaaFeatures AnalyzeTAAShader(const std::byte* code, size_t size)
{
   const uint32_t* code_u32 = reinterpret_cast<const uint32_t*>(code);
   const size_t size_u32 = size / sizeof(uint32_t);

   // 1. Scan for Opcodes and AA_TONE / AA_YCOCG / AA_BICUBIC / AA_FORCE_ALPHA_CLAMP signatures.
   size_t min_max_count = 0;
   size_t min_max_4ch_count = 0;
   bool has_gather4 = false;
   bool has_lds_op = false;

   bool has_1_5 = false;
   bool has_2_5 = false;
   bool has_ycocg = false;
   bool has_hdr_tone = false;
   uint64_t tone_denom_regs = 0;

   size_t offset = 0;

   while (offset < size_u32)
   {
      const uint32_t token = code_u32[offset];
      const uint32_t opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      uint32_t len = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      len = len == 0 ? 1 : len; // Safety

      if (offset + len > size_u32)
         break;

      // Track temp destination register for Karis AA_TONE pattern: rcp(color * exposure + 4.0)
      size_t operand_offset = 1;
      if (DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token))
      {
         operand_offset = 2;
      }

      int32_t dst_reg = -1;
      uint32_t dst_mask = 0;
      if (operand_offset + 1 < len)
      {
         const uint32_t dst_tok = code_u32[offset + operand_offset];
         if (DECODE_D3D10_SB_OPERAND_TYPE(dst_tok) == D3D10_SB_OPERAND_TYPE_TEMP &&
            DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(dst_tok) == D3D10_SB_OPERAND_INDEX_1D &&
            DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, dst_tok) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
         {
            size_t idx_pos = operand_offset + 1;
            uint32_t cur = dst_tok;
            while (DECODE_IS_D3D10_SB_OPERAND_EXTENDED(cur) && idx_pos < len)
            {
               cur = code_u32[offset + idx_pos];
               idx_pos++;
            }
            if (idx_pos < len && code_u32[offset + idx_pos] < 64)
               dst_reg = int32_t(code_u32[offset + idx_pos]);
            if (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(dst_tok) == D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE)
               dst_mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(dst_tok);
         }
      }

      switch (opcode)
      {
      case D3D10_SB_OPCODE_MIN:
      case D3D10_SB_OPCODE_MAX:
         min_max_count++;
         if (dst_mask == D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL)
            min_max_4ch_count++;
         break;
      case D3D10_1_SB_OPCODE_GATHER4:
      case D3D11_SB_OPCODE_GATHER4_PO_C:
      case D3D11_SB_OPCODE_GATHER4_PO:
      case D3D11_SB_OPCODE_GATHER4_C:
         has_gather4 = true;
         break;
      case D3D11_SB_OPCODE_STORE_STRUCTURED:
      case D3D11_SB_OPCODE_LD_STRUCTURED:
         has_lds_op = true;
         break;
      case D3D11_SB_OPCODE_RCP:
         if (tone_denom_regs != 0)
         {
            for (size_t k = operand_offset; k < len; ++k)
            {
               const uint32_t op_tok = code_u32[offset + k];
               if (DECODE_D3D10_SB_OPERAND_TYPE(op_tok) == D3D10_SB_OPERAND_TYPE_TEMP &&
                  DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(op_tok) == D3D10_SB_OPERAND_INDEX_1D &&
                  DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, op_tok) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
               {
                  size_t idx_pos = k + 1;
                  uint32_t cur = op_tok;
                  while (DECODE_IS_D3D10_SB_OPERAND_EXTENDED(cur) && idx_pos < len)
                  {
                     cur = code_u32[offset + idx_pos];
                     idx_pos++;
                  }
                  if (idx_pos < len && code_u32[offset + idx_pos] < 64)
                  {
                     const uint32_t src_reg = code_u32[offset + idx_pos];
                     if (k > operand_offset && (tone_denom_regs & (uint64_t(1) << src_reg)) != 0)
                        has_hdr_tone = true;
                  }
                  k = idx_pos;
               }
            }
         }
         break;
      default:
         break;
      }

      // Scan for Immediate Constants in this instruction
      bool has_4_0 = false;

      // Iterate through potential operands
      for (size_t k = operand_offset; k < len; ++k)
      {
         uint32_t operand_token = code_u32[offset + k];

         // Check if it is an immediate operand
         if (DECODE_D3D10_SB_OPERAND_TYPE(operand_token) == D3D10_SB_OPERAND_TYPE_IMMEDIATE32)
         {
            // Handle extended operand tokens
            size_t val_idx = k + 1;
            uint32_t curr_op_tok = operand_token;
            while (DECODE_IS_D3D10_SB_OPERAND_EXTENDED(curr_op_tok) && (val_idx < len))
            {
               curr_op_tok = code_u32[offset + val_idx];
               val_idx++;
            }

            // Determine number of components
            D3D10_SB_OPERAND_NUM_COMPONENTS num_comps_enum = DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(operand_token);
            int num_comps = 0;
            if (num_comps_enum == D3D10_SB_OPERAND_1_COMPONENT)
               num_comps = 1;
            else if (num_comps_enum == D3D10_SB_OPERAND_4_COMPONENT)
               num_comps = 4;

            if (num_comps > 0 && (val_idx + num_comps <= len))
            {
               const float* values = reinterpret_cast<const float*>(&code_u32[offset + val_idx]);

               for (int i = 0; i < num_comps; ++i)
               {
                  if (values[i] == 1.5f)
                     has_1_5 = true;
                  if (values[i] == 2.5f || values[i] == -2.5f)
                     has_2_5 = true;
                  if (values[i] == 4.0f)
                     has_4_0 = true;
               }

               if (num_comps == 4)
               {
                  // Check for YCoCg: 1.0, 1.0, 2.0
                  if (values[0] == 1.0f && values[1] == 1.0f && values[2] == 2.0f)
                     has_ycocg = true;
                  // Check for YCoCg: -1.0, -1.0, 2.0
                  if (values[0] == -1.0f && values[1] == -1.0f && values[2] == 2.0f)
                     has_ycocg = true;
               }

               // Advance k to skip the values
               k = val_idx + num_comps - 1;
            }
         }
      }

      if (dst_reg >= 0)
      {
         const uint64_t bit = uint64_t(1) << dst_reg;
         if ((opcode == D3D10_SB_OPCODE_ADD || opcode == D3D10_SB_OPCODE_MAD) && has_4_0)
            tone_denom_regs |= bit;
         else
            tone_denom_regs &= ~bit;
      }

      offset += len;
   }

   TaaFeatures features;
   features.min_max_4ch_count = min_max_4ch_count;
   features.has_ycocg = has_ycocg;
   features.has_bicubic = has_1_5 && has_2_5;
   features.has_hdr_tone = has_hdr_tone;

   float score = 0.0f;

   // Scoring
   if (min_max_count > 15)
   {
      score += 50.0f;
   }

   if (has_gather4)
   {
      score += 20.0f;
   }

   if (has_lds_op)
   {
      score += 20.0f;
   }

   if (features.has_bicubic)
   {
      score += 40.0f;
   }

   if (features.has_ycocg)
   {
      score += 40.0f;
   }

   if (features.has_hdr_tone)
   {
      score += 30.0f;
   }

   features.confidence = score;
   return features;
}

bool IsUE4TAACandidate(const std::byte* code, size_t size, uint64_t shader_hash, TAAShaderInfo& taa_shader_info)
{
   // detects if the shader is a UE4 TAA Pixel Shader
   // first we should check resource declarations for textures:
   // taa usually has two color textures (the current frame and the history frame)
   // depth texture
   // velocity texture (unorm RG texture)
   // they should all have return type float on all components
   // iterate over bytecode, texture declarations are usually near the top so we should look until we find the first dcl_resource
   // they are likely consecutive so we iterate until we find a non dcl_resource opcode
   // dcl_resource tN, resourceType, returnType(s) this is the assembly signature
   // after we should look for decode velocity instructions to confirm

   const uint32_t* code_u32 = reinterpret_cast<const uint32_t*>(code);
   const size_t size_u32 = size / sizeof(uint32_t);
   bool found_non_texture_declaration = false;
   size_t offset = 0;
   size_t detected_2d_texture_float_count = 0;
   size_t detected_3d_texture_float_count = 0; // can be dithering texture, should hopefully always be just one or none
   int32_t max_texture_register = -1;
   int32_t output_count = 0;
   while (offset < size_u32 && !found_non_texture_declaration)
   {
      // code_u32[offset] is the current instruction
      // code_u32[offset + 1] is the first operand
      // code_u32[offset + 2] operand index
      // code_u32[offset + 3] is the resource return type
      const uint32_t token = code_u32[offset];
      const uint32_t opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      uint32_t len = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      const uint32_t resource_type = DECODE_D3D10_SB_RESOURCE_DIMENSION(token);
      len = len == 0 ? 1 : len;

      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE)
      {
         if (size_u32 - offset < 4) return false;
         // check resource type and return type
         const uint32_t resource_return_type_token = code_u32[offset + 3];
         const uint32_t register_index = code_u32[offset + 2]; // asume immediate32
         bool all_float_return =
            DECODE_D3D10_SB_RESOURCE_RETURN_TYPE(resource_return_type_token, D3D10_SB_4_COMPONENT_X) == D3D10_SB_RETURN_TYPE_FLOAT &&
            DECODE_D3D10_SB_RESOURCE_RETURN_TYPE(resource_return_type_token, D3D10_SB_4_COMPONENT_Y) == D3D10_SB_RETURN_TYPE_FLOAT &&
            DECODE_D3D10_SB_RESOURCE_RETURN_TYPE(resource_return_type_token, D3D10_SB_4_COMPONENT_Z) == D3D10_SB_RETURN_TYPE_FLOAT &&
            DECODE_D3D10_SB_RESOURCE_RETURN_TYPE(resource_return_type_token, D3D10_SB_4_COMPONENT_W) == D3D10_SB_RETURN_TYPE_FLOAT;

         max_texture_register = std::max<int32_t>(max_texture_register, static_cast<int32_t>(register_index));
         // velocity texture is usually a 2D texture with unorm RG return type
         if (resource_type == D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D && all_float_return)
         {
            detected_2d_texture_float_count++;
         }
         else if (resource_type == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D && all_float_return)
         {
            detected_3d_texture_float_count++;
         }
         offset += len;
      }
      else if (opcode == D3D10_SB_OPCODE_DCL_OUTPUT || opcode == D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED)
      {
         output_count++;
         offset += len;
      }
      else if ((opcode >= D3D11_SB_OPCODE_DCL_STREAM && opcode <= D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED) ||
         (opcode >= D3D10_SB_OPCODE_DCL_RESOURCE && opcode <= D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS) || opcode == D3D11_SB_OPCODE_DCL_GS_INSTANCE_COUNT)
      {
         offset += len;
      }
      else
      {
         found_non_texture_declaration = true;
      }
   }

   if (detected_2d_texture_float_count < 4 || detected_3d_texture_float_count > 1)
      return false;

   if (output_count > 1)
      taa_shader_info.has_multiple_render_targets = true;

   taa_shader_info.max_texture_register = static_cast<int32_t>(max_texture_register);
   // now look for velocity decode instructions
   // usually velocity is decoded with a sequence like:
   // float2 DecodeVelocityFromTexture(float2 In)
   // {
   // #if 1
   //     return (In - (32767.0f / 65535.0f)) / (0.499f * 0.5f);
   // #else // MAD layout to help compiler. This is what UE/FF7 used but it's an unnecessary approximation
   //     const float InvDiv = 1.0f / (0.499f * 0.5f);
   //     return In * InvDiv - 32767.0f / 65535.0f * InvDiv;
   // #endif
   // }
   // in hlsl
   // in assembly it looks something like:
   // add r5.yz, r5.yyzy, l(0.000000, -0.499992, -0.499992, 0.000000) this one seems to vary
   // mul r5.yz, r5.yyzy, l(0.000000, 4.008016, 4.008016, 0.000000)
   // in some games this operation is made with a mad instruction instead of add+mul
   // mad r1.yz, r1.zzyz, l(0.000000, 4.008016, 4.008016, 0.000000), l(0.000000, -2.003978, -2.003978, 0.000000)
   // we should look for the immediate values using ScanMemoryForPattern
   // then look backwards for an add/mul? probably not needed

   word_t mul_1;
   mul_1.f = 4.00801611f;
   word_t mul_2;
   mul_2.f = 0.000000f;
   std::vector<std::byte> mul_pattern_bytes = {
      std::byte{mul_1.b[0]}, std::byte{mul_1.b[1]}, std::byte{mul_1.b[2]}, std::byte{mul_1.b[3]},
      std::byte{mul_1.b[0]}, std::byte{mul_1.b[1]}, std::byte{mul_1.b[2]}, std::byte{mul_1.b[3]}};
   std::vector<const std::byte*> mul_hits = System::Memory::ScanForPattern({code, size}, mul_pattern_bytes);
   bool found_mul_pattern = !mul_hits.empty();

   mul_pattern_bytes = {
      std::byte{mul_1.b[0]}, std::byte{mul_1.b[1]}, std::byte{mul_1.b[2]}, std::byte{mul_1.b[3]},
      std::byte{mul_2.b[0]}, std::byte{mul_2.b[1]}, std::byte{mul_2.b[2]}, std::byte{mul_2.b[3]},
      std::byte{mul_1.b[0]}, std::byte{mul_1.b[1]}, std::byte{mul_1.b[2]}, std::byte{mul_1.b[3]}};
   mul_hits = System::Memory::ScanForPattern({code, size}, mul_pattern_bytes);
   found_mul_pattern = found_mul_pattern || !mul_hits.empty();

   mul_pattern_bytes = {
      std::byte{mul_1.b[0]}, std::byte{mul_1.b[1]}, std::byte{mul_1.b[2]}, std::byte{mul_1.b[3]},
      std::byte{mul_2.b[0]}, std::byte{mul_2.b[1]}, std::byte{mul_2.b[2]}, std::byte{mul_2.b[3]},
      std::byte{mul_2.b[0]}, std::byte{mul_2.b[1]}, std::byte{mul_2.b[2]}, std::byte{mul_2.b[3]},
      std::byte{mul_1.b[0]}, std::byte{mul_1.b[1]}, std::byte{mul_1.b[2]}, std::byte{mul_1.b[3]}};
   mul_hits = System::Memory::ScanForPattern({code, size}, mul_pattern_bytes);
   found_mul_pattern = found_mul_pattern || !mul_hits.empty();

   // check if it has any type of loops, if so it's not likely to be TAA. Good sanity check to avoid false positives.
   if (!found_mul_pattern)
      return false;

   word_t loop_opcode;
   loop_opcode.u = ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_LOOP) |
      ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1);
   word_t endloop_opcode;
   endloop_opcode.u = ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_ENDLOOP) |
      ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1);
   std::vector<std::byte> loop_pattern = {
      std::byte{loop_opcode.b[0]},
      std::byte{loop_opcode.b[1]},
      std::byte{loop_opcode.b[2]},
      std::byte{loop_opcode.b[3]},
   };

   std::vector<const std::byte*> loop_hits = System::Memory::ScanForPattern({code, size}, loop_pattern);
   std::vector<std::byte> endloop_pattern = {
      std::byte{endloop_opcode.b[0]},
      std::byte{endloop_opcode.b[1]},
      std::byte{endloop_opcode.b[2]},
      std::byte{endloop_opcode.b[3]},
   };
   std::vector<const std::byte*> endloop_hits = System::Memory::ScanForPattern({code, size}, endloop_pattern);
   if (!loop_hits.empty() || !endloop_hits.empty())
   {
      if (loop_hits.size() == endloop_hits.size())
      {
         return false;
      }
   }

   const TaaFeatures features = AnalyzeTAAShader(code, size);
   // Half-res Diaphragm DOF TAA (e.g. UE 4.27 0xC2367BC9) disables AA_TONE and AA_YCOCG while enabling 4-channel alpha/CoC clamping.
   // Main TAA/TAAU enables AA_TONE and/or AA_YCOCG (or UE 4.18 AA_BICUBIC without 4-channel CoC clamping).
   const bool is_main_taa_profile = features.has_ycocg || features.has_hdr_tone || (features.has_bicubic && features.min_max_4ch_count == 0);
   if (!is_main_taa_profile || features.confidence < 60.0f)
   {
      Log::Info("UE4 TAA Shader detection for shader {:#08X} failed (confidence={:.2f}%, ycocg={}, tone={}, bicubic={}, minmax4ch={})",
         shader_hash, features.confidence, features.has_ycocg, features.has_hdr_tone, features.has_bicubic, features.min_max_4ch_count);
      return false;
   }
   Log::Info("UE4 TAA Shader detection for shader {:#08X} succeeded (confidence={:.2f}%, ycocg={}, tone={}, bicubic={}, minmax4ch={})",
      shader_hash, features.confidence, features.has_ycocg, features.has_hdr_tone, features.has_bicubic, features.min_max_4ch_count);
   return true;
}

bool FindShaderInfo(const std::byte* code, size_t size, TAAShaderInfo& taa_shader_info)
{
   // The strategy here is to identify the largest cbuffer (likely global cbuffer) and look for 4 consecutive float4 loads from it
   // with indices that make a range of a 4x4 matrix (the mask xywx can be a hint too)
   // below is an example from an Unreal Engine 4 TAA shader
   // mul r3.xyz, r0.wwww, cb1[119].xywx
   // mad r3.xyz, r0.zzzz, cb1[118].xywx, r3.xyzx
   // mad r3.xyz, r2.xxxx, cb1[120].xywx, r3.xyzx
   // add r3.xyz, r3.xyzx, cb1[121].xywx
   // one way to do it is to scan for all operand tokens that are cbuffer loads, then group them by cbuffer index and look for 4 consecutive indices
   // can use the pointer address to check if the operands are in instructions close to each other, we can use some heuristics with an average instruction size
   // and look for 4 indices that are a max of x instructions apart

   const uint32_t* code_u32 = reinterpret_cast<const uint32_t*>(code);
   const size_t size_u32 = size / sizeof(uint32_t);
   uint32_t* max_cbuffer_declaration = FindLargestCBufferDeclaration(code_u32, size_u32);

   if (max_cbuffer_declaration == nullptr)
      return false;
   // cb1[121].xywx
   word_t cbuffer_operand_pattern_tok;
   word_t cbuffer_operand_register;
   cbuffer_operand_register.u = max_cbuffer_declaration[2];

   std::vector<std::byte> cbuffer_operand_pattern(8);
   cbuffer_operand_pattern[4] = std::byte{cbuffer_operand_register.b[0]};
   cbuffer_operand_pattern[5] = std::byte{cbuffer_operand_register.b[1]};
   cbuffer_operand_pattern[6] = std::byte{cbuffer_operand_register.b[2]};
   cbuffer_operand_pattern[7] = std::byte{cbuffer_operand_register.b[3]};

   auto scan_pattern = [&](uint32_t swizzle, uint32_t index_representation) {
      cbuffer_operand_pattern_tok.u =
         ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) |
         ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
         swizzle |
         ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER) |
         ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) |
         ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32) |
         ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, index_representation);

      cbuffer_operand_pattern[0] = std::byte{cbuffer_operand_pattern_tok.b[0]};
      cbuffer_operand_pattern[1] = std::byte{cbuffer_operand_pattern_tok.b[1]};
      cbuffer_operand_pattern[2] = std::byte{cbuffer_operand_pattern_tok.b[2]};
      cbuffer_operand_pattern[3] = std::byte{cbuffer_operand_pattern_tok.b[3]};

      return System::Memory::ScanForPattern({code, size}, cbuffer_operand_pattern);
   };

   std::vector<const std::byte*> cbuffer_operand_hits;

   // Try xywx (0, 1, 3, 0)
   uint32_t swizzle_xywx = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(0, 1, 3, 0);
   auto hits = scan_pattern(swizzle_xywx, D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
   cbuffer_operand_hits.insert(cbuffer_operand_hits.end(), hits.begin(), hits.end());

   hits = scan_pattern(swizzle_xywx, D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE);
   cbuffer_operand_hits.insert(cbuffer_operand_hits.end(), hits.begin(), hits.end());

   if (cbuffer_operand_hits.size() < 4) // try xxyw instead of xywx
   {
      cbuffer_operand_hits.clear();
      uint32_t swizzle_xxyw = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(0, 0, 1, 3);

      hits = scan_pattern(swizzle_xxyw, D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
      cbuffer_operand_hits.insert(cbuffer_operand_hits.end(), hits.begin(), hits.end());

      hits = scan_pattern(swizzle_xxyw, D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE);
      cbuffer_operand_hits.insert(cbuffer_operand_hits.end(), hits.begin(), hits.end());

      if (cbuffer_operand_hits.size() < 4)
         return false; // not enough hits
   }

   // iterate over hits and store the index (word after the register) and the instruction offset (to group by proximity)

   std::set<uint32_t> indices;
   for (const std::byte* hit : cbuffer_operand_hits)
   {
      size_t hit_offset = static_cast<size_t>(hit - code);
      if (hit_offset + 12 > size)
         continue; // out of bounds
      const uint32_t* hit_token = reinterpret_cast<const uint32_t*>(hit);
      uint32_t index = hit_token[2];
      indices.insert(index);
   }

   if (indices.size() < 4)
      return false; // not enough unique indices

   // copy to array and look for 4 consecutive indices
   std::vector<uint32_t> index_array(indices.begin(), indices.end());
   // std::sort(index_array.code_u32(), index_array.end()); // should already be sorted in a set

   // we need to read to find all potential candidates for PrevClipToClip matrix
   // so we look for 4 consecutive indices
   // if there are multiple candidates we pick the one with the highest average index (likely to be near the end of the cbuffer)

   // loop backwards
   int32_t best_start = -1;
   for (size_t i = index_array.size(); i >= 4; i--)
   {
      if (index_array[i - 1] - index_array[i - 4] == 3)
      {
         best_start = static_cast<int32_t>(index_array[i - 4]);
         break;
      }
   }

   taa_shader_info.clip_to_prev_clip_start_index = best_start;
   taa_shader_info.global_buffer_register_index = cbuffer_operand_register.u;
   taa_shader_info.declared_cbuffer_size = max_cbuffer_declaration[3];

   return true;
}

bool Collect(const Call& call, const TAAShaderInfo& info, Inputs& inputs)
{
   ComPtr<ID3D11View> output;
   if (call.dispatch)
   {
      ComPtr<ID3D11UnorderedAccessView> uav;
      call.context->CSGetUnorderedAccessViews(0, 1, &uav);
      output = uav;
   }
   else
   {
      ComPtr<ID3D11RenderTargetView> rtv;
      call.context->OMGetRenderTargets(1, &rtv, nullptr);
      inputs.target_rtv = rtv;
      output = rtv;
   }
   if (!output) return false;
   ComPtr<ID3D11Resource> target;
   output->GetResource(&target);
   if (FAILED(target.As(&inputs.target))) return false;
   inputs.target->GetDesc(&inputs.output_desc);
   if (inputs.output_desc.SampleDesc.Count != 1 || inputs.output_desc.ArraySize != 1) return false;
   int colors = 0;
   for (UINT slot = 0; slot < 16; ++slot)
   {
      ComPtr<ID3D11ShaderResourceView> srv;
      if (call.dispatch)
         call.context->CSGetShaderResources(slot, 1, &srv);
      else
         call.context->PSGetShaderResources(slot, 1, &srv);
      if (!srv) continue;
      ComPtr<ID3D11Resource> resource;
      srv->GetResource(&resource);
      ComPtr<ID3D11Texture2D> texture;
      if (FAILED(resource.As(&texture))) continue;
      D3D11_TEXTURE2D_DESC desc{};
      texture->GetDesc(&desc);
      if (desc.Width <= 32 || desc.Height <= 32 || desc.SampleDesc.Count != 1) continue;
      switch (desc.Format)
      {
      case DXGI_FORMAT_R11G11B10_FLOAT:
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
         if (!colors++)
         {
            inputs.color = texture;
            inputs.source_desc = desc;
         }
         break;
      case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
      case DXGI_FORMAT_R24G8_TYPELESS:
      case DXGI_FORMAT_R32G8X24_TYPELESS:
      case DXGI_FORMAT_D24_UNORM_S8_UINT:
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_D16_UNORM:
         if (!inputs.depth)
         {
            inputs.depth = srv;
            inputs.depth_size = {desc.Width, desc.Height};
         }
         break;
      case DXGI_FORMAT_R16G16_UNORM:
      case DXGI_FORMAT_R16G16B16A16_UNORM:
         if (!inputs.velocity)
         {
            inputs.velocity = srv;
            inputs.velocity_size = {desc.Width, desc.Height};
         }
         break;
      default: break;
      }
   }
   return colors >= (info.is_known ? 1 : 2) && inputs.depth && inputs.velocity;
}

ViewportRect GetSROutputRect(const Call& call, const Inputs& inputs, uint2 render, uint2 src_origin)
{
   const auto& src = inputs.source_desc;
   const auto& dst = inputs.output_desc;
   if (!SizeMatchesPadded(inputs.velocity_size, inputs.depth_size) || !SizeMatchesPadded({src.Width, src.Height}, inputs.depth_size) ||
      src_origin.x + render.x > inputs.depth_size.x + 4 || src_origin.y + render.y > inputs.depth_size.y + 4) return {};
   if (src_origin.x + render.x > src.Width + 4 || src_origin.y + render.y > src.Height + 4 || render.x > dst.Width + 4 || render.y > dst.Height + 4) return {};
   if (call.dispatch)
      return {.origin = src_origin, .size = src.Width == dst.Width && src.Height == dst.Height ? render : uint2{dst.Width, dst.Height}};
   UINT count = 1;
   D3D11_VIEWPORT viewport{};
   call.context->RSGetViewports(&count, &viewport);
   if (!count) return {.origin = {}, .size = {dst.Width, dst.Height}};
   if (viewport.TopLeftX < 0.f || viewport.TopLeftY < 0.f || viewport.Width < 1.f || viewport.Height < 1.f) return {};
   const uint2 origin = {UINT(viewport.TopLeftX + 0.5f), UINT(viewport.TopLeftY + 0.5f)};
   if (origin.x >= dst.Width || origin.y >= dst.Height) return {};
   return {
      .origin = origin,
      .size = {std::min(dst.Width - origin.x, UINT(viewport.Width + 0.5f)), std::min(dst.Height - origin.y, UINT(viewport.Height + 0.5f))},
   };
}

void CopySROutput(const Call& call, const Inputs& inputs, const DB::D3D11::Texture& result, uint2 size, ViewportRect dst_rect)
{
   const uint2 target = {inputs.output_desc.Width, inputs.output_desc.Height};
   if (inputs.target_rtv && (size.x > target.x + 4 || size.y > target.y + 4) &&
      Draw::D3D11::Scale(call.context, result.srv.Get(), inputs.target_rtv.Get(), {.viewport_origin = dst_rect.origin, .viewport_size = dst_rect.size}))
      return;
   if (dst_rect.origin.x >= target.x || dst_rect.origin.y >= target.y)
      return;
   const D3D11_BOX area{0, 0, 0, std::min(size.x, target.x - dst_rect.origin.x), std::min(size.y, target.y - dst_rect.origin.y), 1};
   call.context->CopySubresourceRegion(inputs.target.Get(), 0, dst_rect.origin.x, dst_rect.origin.y, 0, result.resource.Get(), 0, &area);
}

bool IsScaledMirror(const std::optional<Resources::Mirrors::MirrorSummary>& summary)
{
   return summary && summary->is_scaled;
}

// False: the target can't be scaled, nothing was written
bool CopyEarlyScaledOutput(const Call& call, const Inputs& inputs, const DB::D3D11::Texture& result, uint2 size, ViewportRect dst_rect, uint32_t shader_hash)
{
   if (!inputs.target_rtv)
      return false;
   // An earlier pass of this TAA may have seeded it
   const bool already_scaled = IsScaledMirror(Resources::Mirrors::FindMirrorSummary(inputs.target.Get()));
   ID3D11RenderTargetView* const scaled = Resources::Mirrors::SeedScaledTarget(call.device, inputs.target_rtv.Get(), shader_hash);
   if (!scaled)
      return false;
   ComPtr<ID3D11Resource> mirror;
   scaled->GetResource(&mirror);
   const Resources::Upgrade::TextureInfo info = Resources::Mirrors::FindMirrorSummary(mirror.Get())->mirror_info;
   const uint2 scaled_origin = {
      inputs.output_desc.Width ? std::min(info.width, UINT(std::lround(double(dst_rect.origin.x) * info.width / inputs.output_desc.Width))) : 0u,
      inputs.output_desc.Height ? std::min(info.height, UINT(std::lround(double(dst_rect.origin.y) * info.height / inputs.output_desc.Height))) : 0u,
   };
   if (scaled_origin.x < info.width && scaled_origin.y < info.height)
   {
      const D3D11_BOX area{0, 0, 0, std::min(size.x, info.width - scaled_origin.x), std::min(size.y, info.height - scaled_origin.y), 1};
      call.context->CopySubresourceRegion(mirror.Get(), 0, scaled_origin.x, scaled_origin.y, 0, result.resource.Get(), 0, &area);
   }
   // The next frame reads its history before the scaling window opens
   if (!already_scaled)
      CopySROutput(call, inputs, result, size, dst_rect);
   return true;
}

bool DecodeMotionVectorsPS(const Call& call, const Inputs& inputs, const DB::D3D11::Texture& output, ID3D11SamplerState* sampler, uint2 size)
{
   ComPtr<ID3D11ShaderResourceView> prior;
   call.context->PSGetShaderResources(1, 1, &prior);
   call.context->PSSetShaderResources(1, 1, inputs.velocity.GetAddressOf());
   const bool drawn = Draw::D3D11::DrawFullscreen(call.context, {.shaders = {.vertex_shader = Utils::Hash::Name("Copy_VS"), .pixel_shader = PS}, .source = inputs.depth.Get(), .target = output.rtv.Get(), .viewport_size = size, .sampler = sampler});
   call.context->PSSetShaderResources(1, 1, prior.GetAddressOf());
   return drawn;
}

bool DecodeMotionVectorsCS(const Call& call, const Inputs& inputs, const DB::D3D11::Texture& output, ID3D11SamplerState* sampler, uint2 size)
{
   auto* context = call.context;
   Draw::D3D11::StateStack saved{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(context, saved);
   if (!UE::BindShader(call, CS, ShaderStage::Compute)) return false;
   ID3D11ShaderResourceView* srvs[]{inputs.depth.Get(), inputs.velocity.Get()};
   context->CSSetShaderResources(0, 2, srvs);
   context->CSSetSamplers(0, 1, &sampler);
   context->CSSetUnorderedAccessViews(0, 1, output.uav.GetAddressOf(), nullptr);
   context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   Draw::D3D11::Restore(context, saved);
   return true;
}

bool CollectD3D12(const Game::D3D12::Call& call, const TAAShaderInfo& info, InputsD3D12& inputs)
{
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   inputs.target = call.dispatch ? DB::D3D12::FindBoundUAV(call.command_list, ShaderStage::Compute, 0) : DB::D3D12::FindBoundRTV(call.command_list, 0);
   if (!inputs.target) return false;
   inputs.output_desc = inputs.target->GetDesc();
   if (inputs.output_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || inputs.output_desc.SampleDesc.Count != 1 || inputs.output_desc.DepthOrArraySize != 1)
      return false;
   const Shaders::Database::D3D12::Pipeline* const tracked = Shaders::Variants::D3D12::GetBoundPipeline(call.command_list).tracked;
   const Shaders::Database::Shader* const shader = tracked ? tracked->shaders[size_t(stage)] : nullptr;
   const UINT max_slots = std::min<UINT>(UINT(info.max_texture_register) + 1u, 16u);
   int colors = 0;
   for (UINT slot = 0; slot < max_slots; ++slot)
   {
      if (shader && !shader->declared.HasSRV(slot)) continue;
      const auto srv = DB::D3D12::FindBoundSRV(call.command_list, stage, slot);
      if (!srv || !srv->resource) continue;
      const D3D12_RESOURCE_DESC desc = srv->resource->GetDesc();
      if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width <= 32 || desc.Height <= 32 || desc.SampleDesc.Count != 1) continue;
      switch (desc.Format)
      {
      case DXGI_FORMAT_R11G11B10_FLOAT:
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
         if (!colors++)
         {
            inputs.color = srv->resource;
            inputs.source_desc = desc;
         }
         break;
      case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
      case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
      case DXGI_FORMAT_R24G8_TYPELESS:
      case DXGI_FORMAT_R32G8X24_TYPELESS:
      case DXGI_FORMAT_D24_UNORM_S8_UINT:
      case DXGI_FORMAT_R32_TYPELESS:
      case DXGI_FORMAT_D16_UNORM:
         if (!inputs.depth)
         {
            inputs.depth = srv->resource;
            inputs.depth_size = {UINT(desc.Width), desc.Height};
         }
         break;
      case DXGI_FORMAT_R16G16_UNORM:
      case DXGI_FORMAT_R16G16B16A16_UNORM:
         if (!inputs.velocity)
         {
            inputs.velocity = srv->resource;
            inputs.velocity_size = {UINT(desc.Width), desc.Height};
         }
         break;
      default: break;
      }
   }
   return colors >= (info.is_known ? 1 : 2) && inputs.depth && inputs.velocity;
}

ViewportRect GetSROutputRectD3D12(const Game::D3D12::Call& call, const InputsD3D12& inputs, uint2 render, uint2 src_origin)
{
   const auto& src = inputs.source_desc;
   const auto& dst = inputs.output_desc;
   if (!SizeMatchesPadded(inputs.velocity_size, inputs.depth_size) || !SizeMatchesPadded({UINT(src.Width), src.Height}, inputs.depth_size) ||
      src_origin.x + render.x > inputs.depth_size.x + 4 || src_origin.y + render.y > inputs.depth_size.y + 4) return {};
   if (src_origin.x + render.x > UINT(src.Width) + 4 || src_origin.y + render.y > src.Height + 4 || render.x > UINT(dst.Width) + 4 || render.y > dst.Height + 4) return {};
   if (call.dispatch)
      return {.origin = src_origin, .size = src.Width == dst.Width && src.Height == dst.Height ? render : uint2{UINT(dst.Width), dst.Height}};
   const auto viewport = Draw::D3D12::GetViewport(call.command_list, 0);
   if (!viewport) return {.origin = {}, .size = {UINT(dst.Width), dst.Height}};
   if (viewport->TopLeftX < 0.f || viewport->TopLeftY < 0.f || viewport->Width < 1.f || viewport->Height < 1.f) return {};
   const uint2 origin = {UINT(viewport->TopLeftX + 0.5f), UINT(viewport->TopLeftY + 0.5f)};
   if (origin.x >= UINT(dst.Width) || origin.y >= dst.Height) return {};
   return {
      .origin = origin,
      .size = {std::min(UINT(dst.Width) - origin.x, UINT(viewport->Width + 0.5f)), std::min(dst.Height - origin.y, UINT(viewport->Height + 0.5f))},
   };
}

void CopySROutputD3D12(ID3D12GraphicsCommandList* command_list, ID3D12Resource* target, D3D12_RESOURCE_STATES target_state, ID3D12Resource* source,
   D3D12_RESOURCE_STATES source_state, uint2 size, uint2 src_origin = {}, uint2 dst_origin = {})
{
   std::array<D3D12_RESOURCE_BARRIER, 2> pre = {};
   UINT count = 0;
   if (source_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
      pre[count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE}};
   if (target_state != D3D12_RESOURCE_STATE_COPY_DEST)
      pre[count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, target_state, D3D12_RESOURCE_STATE_COPY_DEST}};
   Hooks::Scope::Guard scope;
   if (count)
      command_list->ResourceBarrier(count, pre.data());
   const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = target, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
   const D3D12_TEXTURE_COPY_LOCATION from = {.pResource = source, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
   const D3D12_BOX area{src_origin.x, src_origin.y, 0, src_origin.x + size.x, src_origin.y + size.y, 1};
   command_list->CopyTextureRegion(&to, dst_origin.x, dst_origin.y, 0, &from, &area);
   for (UINT i = 0; i < count; ++i)
      std::swap(pre[i].Transition.StateBefore, pre[i].Transition.StateAfter);
   if (count)
      command_list->ResourceBarrier(count, pre.data());
}

void WriteSROutputD3D12(const Game::D3D12::Call& call, const InputsD3D12& inputs, D3D12_RESOURCE_STATES target_state, const DB::D3D12::Texture& result, uint2 size, ViewportRect dst_rect)
{
   const uint2 target = {UINT(inputs.output_desc.Width), inputs.output_desc.Height};
   if ((size.x > target.x + 4 || size.y > target.y + 4) &&
      Draw::D3D12::Scale(call.command_list, inputs.target.Get(), result.resource.Get(),
         {.destination_state = target_state, .source_state = result.state, .viewport_origin = dst_rect.origin, .viewport_size = dst_rect.size}))
      return;
   if (dst_rect.origin.x >= target.x || dst_rect.origin.y >= target.y)
      return;
   CopySROutputD3D12(call.command_list, inputs.target.Get(), target_state, result.resource.Get(), result.state,
      {std::min(size.x, target.x - dst_rect.origin.x), std::min(size.y, target.y - dst_rect.origin.y)}, {}, dst_rect.origin);
}

// False: the target can't be scaled, or its mirror isn't made yet, nothing was written
bool CopyEarlyScaledOutput(const Game::D3D12::Call& call, const InputsD3D12& inputs, D3D12_RESOURCE_STATES target_state, const DB::D3D12::Texture& result, uint2 size,
   ViewportRect dst_rect, uint32_t shader_hash)
{
   // An earlier pass of this TAA may have seeded it
   const bool already_scaled = IsScaledMirror(Resources::Mirrors::FindMirrorSummary(inputs.target.Get()));
   ID3D12Resource* const scaled = Resources::Mirrors::SeedScaledTarget(call.device, inputs.target.Get(), shader_hash);
   if (!scaled)
      return false;
   const Resources::Upgrade::TextureInfo info = Resources::Mirrors::FindMirrorSummary(scaled)->mirror_info;
   const uint2 scaled_origin = {
      inputs.output_desc.Width ? std::min(info.width, UINT(std::lround(double(dst_rect.origin.x) * info.width / double(inputs.output_desc.Width)))) : 0u,
      inputs.output_desc.Height ? std::min(info.height, UINT(std::lround(double(dst_rect.origin.y) * info.height / inputs.output_desc.Height))) : 0u,
   };
   if (scaled_origin.x < info.width && scaled_origin.y < info.height)
   {
      CopySROutputD3D12(call.command_list, scaled, target_state, result.resource.Get(), result.state,
         {std::min(size.x, info.width - scaled_origin.x), std::min(size.y, info.height - scaled_origin.y)}, {}, scaled_origin);
   }
   // The next frame reads its history before the scaling window opens
   if (!already_scaled)
      WriteSROutputD3D12(call, inputs, target_state, result, size, dst_rect);
   return true;
}
} // namespace

void Register()
{
   constexpr std::pair<std::string_view, std::string_view> pixel[] = {{"CS", "0"}}, compute[] = {{"CS", "1"}};
   Shaders::Files::AddCustom({.name = "UE_MotionPS", .file = MOTION, .target = "ps_5_0", .defines = pixel});
   Shaders::Files::AddCustom({.name = "UE_MotionCS", .file = MOTION, .target = "cs_5_0", .defines = compute});
   Resources::Database::RegisterRuntimeTexture("ue_velocity", Resources::Database::Invalidation::SwapchainResize | Resources::Database::Invalidation::RenderResolutionChange);
   Resources::Database::RegisterRuntimeTexture("ue_sr_color", Resources::Database::Invalidation::SwapchainResize | Resources::Database::Invalidation::RenderResolutionChange);
   Resources::Database::RegisterRuntimeTexture("ue_sr_depth", Resources::Database::Invalidation::SwapchainResize | Resources::Database::Invalidation::RenderResolutionChange);
}

void Track(State& state, uint32_t hash, std::span<const uint8_t> code)
{
   TAAShaderInfo info{};
   const auto* bytes = reinterpret_cast<const std::byte*>(code.data());
   if (!IsUE4TAACandidate(bytes, code.size(), hash, info))
      return;
   const bool found_cb = FindShaderInfo(bytes, code.size(), info) &&
      info.clip_to_prev_clip_start_index >= 0 &&
      size_t(info.clip_to_prev_clip_start_index) + 4 <= info.declared_cbuffer_size &&
      info.global_buffer_register_index >= 0 &&
      info.global_buffer_register_index < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
   info.has_bytecode_info = found_cb;
   if (!found_cb)
      Log::Info("UE::SuperResolution: TAA candidate 0x{:08X} tracked without bytecode cb info", hash);
   bool inserted = false;
   {
      std::scoped_lock lock(state.mutex);
      inserted = state.candidates.emplace(hash, info).second;
   }
   if (inserted)
   {
      g_tracked_candidates.fetch_add(1, std::memory_order_relaxed);
      Log::Info("UE::SuperResolution: tracked TAA shader 0x{:08X} (cb{}, clip_to_prev={}, mrt={}, bc={})",
         hash, info.global_buffer_register_index, info.clip_to_prev_clip_start_index, info.has_multiple_render_targets, info.has_bytecode_info);
   }
}

void TrackKnown(State& state, uint32_t hash, TAAShaderInfo info)
{
   info.is_known = true;
   std::scoped_lock lock(state.mutex);
   if (state.candidates.insert_or_assign(hash, info).second)
      g_tracked_candidates.fetch_add(1, std::memory_order_relaxed);
}

Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Call& call)
{
   constexpr auto none = Game::DrawResult::None;
   constexpr auto replaced = Game::DrawResult::Replaced;
   std::scoped_lock lock(state.mutex);
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   const uint32_t shader_hash = call.hashes[size_t(stage)];
   const auto it = state.candidates.find(shader_hash);
   if (it == state.candidates.end() || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return none;
   const auto& info = it->second;
   Inputs inputs;
   if (!Collect(call, info, inputs)) return none;
   auto& device = *call.device_data;
   const bool fills_target = FillsTarget();
   const uint2 output = fills_target ? uint2{inputs.output_desc.Width, inputs.output_desc.Height} : device.GetResolutions().output;
   std::optional<ViewBuffer::View> view = ViewBuffer::Resolve(views, call.context, stage, shader_hash, output);
   if (!view) return none;
   const auto size = view->size;
   if (state.result)
   {
      D3D11_TEXTURE2D_DESC prior{};
      state.result->GetDesc(&prior);
      if (inputs.color != state.source || state.size != size || inputs.output_desc.Format != prior.Format) return none;
      const auto cached = DB::FindTexture(call.device, state.result_entry);
      if (!cached || cached->resource != state.result) return none;
      if (info.has_multiple_render_targets) Draw::RunOriginal(call);
      const ViewportRect out_rect = {.origin = state.out_origin, .size = state.out_size};
      if (!state.early_scaling_active || !IsScaledMirror(Resources::Mirrors::FindMirrorSummary(inputs.target.Get())))
      {
         if (!state.early_scaling_active || !CopyEarlyScaledOutput(call, inputs, *cached, state.output_size, out_rect, shader_hash))
            CopySROutput(call, inputs, *cached, state.output_size, out_rect);
      }
      return replaced;
   }
   const uint2 src_origin = {UINT(std::max(view->view_rect_min.x, 0.f) + 0.5f), UINT(std::max(view->view_rect_min.y, 0.f) + 0.5f)};
   const ViewportRect native_out = GetSROutputRect(call, inputs, size, src_origin);
   const uint32_t dispatch_x = call.dispatch ? call.dispatch->x : 0;
   const uint32_t dispatch_y = call.dispatch ? call.dispatch->y : 0;
   const SRPlan plan = fills_target ? SRPlan{.valid = native_out.size.x && native_out.size.y, .output_size = output} : PlanSROutput(size, output, native_out.size, call.dispatch != nullptr, {inputs.source_desc.Width, inputs.source_desc.Height}, {inputs.output_desc.Width, inputs.output_desc.Height}, dispatch_x, dispatch_y);
   if (!plan.valid) return none;
   const uint2 sr_out = plan.output_size;
   const ViewportRect out_rect = fills_target ? ViewportRect{.origin = {}, .size = output} : native_out;
   {
      std::scoped_lock view_lock(views.mutex);
      views.current = *view;
   }
   device.SetRenderResolution(size, &view->camera);
   device.SetRenderRange(GetRenderSizeRange(size, output));
   ObserveDrsRuntime(size, output);
   const bool active = Effects::SR::IsActive();
   SyncTemporalAASamples(size, sr_out, active);
   if (!active && !Effects::FG::ShouldGenerate()) return none;
   auto mv = DB::GetTexture(call.device, DB::Scene::MOTION_VECTORS, size.x, size.y, DXGI_FORMAT_R32G32_FLOAT,
      D3D11_BIND_SHADER_RESOURCE | (call.dispatch ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_RENDER_TARGET));
   if (!mv) return none;
   ID3D11SamplerState* const sampler = DB::GetSampler(call.device, Resources::Bindings::StaticSampler::PointClamp);
   if (!sampler) return none;
   if (!(call.dispatch ? DecodeMotionVectorsCS(call, inputs, *mv, sampler, size) : DecodeMotionVectorsPS(call, inputs, *mv, sampler, size))) return none;
   ComPtr<ID3D11Resource> depth;
   inputs.depth->GetResource(&depth);
   ID3D11Texture2D* sr_color = inputs.color.Get();
   ID3D11Resource* sr_depth = depth.Get();
   if (src_origin.x || src_origin.y)
   {
      auto cropped_color = DB::GetTexture(call.device, UE_SR_COLOR, size.x, size.y, inputs.source_desc.Format, D3D11_BIND_SHADER_RESOURCE);
      ComPtr<ID3D11Texture2D> depth_tex;
      D3D11_TEXTURE2D_DESC depth_desc{};
      if (SUCCEEDED(depth.As(&depth_tex)))
         depth_tex->GetDesc(&depth_desc);
      auto cropped_depth = depth_desc.Format != DXGI_FORMAT_UNKNOWN
         ? DB::GetTexture(call.device, UE_SR_DEPTH, size.x, size.y, depth_desc.Format, D3D11_BIND_SHADER_RESOURCE)
         : std::optional<DB::D3D11::Texture>{};
      if (!cropped_color || !cropped_depth)
         return none;
      const D3D11_BOX color_box{src_origin.x, src_origin.y, 0, std::min(inputs.source_desc.Width, src_origin.x + size.x),
         std::min(inputs.source_desc.Height, src_origin.y + size.y), 1};
      const D3D11_BOX depth_box{src_origin.x, src_origin.y, 0, std::min(depth_desc.Width, src_origin.x + size.x),
         std::min(depth_desc.Height, src_origin.y + size.y), 1};
      call.context->CopySubresourceRegion(cropped_color->resource.Get(), 0, 0, 0, 0, inputs.color.Get(), 0, &color_box);
      call.context->CopySubresourceRegion(cropped_depth->resource.Get(), 0, 0, 0, 0, depth.Get(), 0, &depth_box);
      sr_color = cropped_color->resource.Get();
      sr_depth = cropped_depth->resource.Get();
   }
   DB::TagResource(call.context, DB::Scene::DEPTH, sr_depth);
   DB::TagResource(call.context, DB::Scene::MOTION_VECTORS);
   DB::TagResource(call.context, DB::Sr::COLOR, sr_color);
   auto result = DB::GetTexture(call.device, DB::Sr::OUTPUT, sr_out.x, sr_out.y, inputs.output_desc.Format,
      D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS);
   if (!result) return none;
   DB::TagResource(call.context, DB::Sr::OUTPUT);
   const PassD3D11 pass = {.render_size = size, .output_size = sr_out, .color = sr_color, .output = result->resource.Get()};
   if (!Effects::SR::Draw(call.context, RunPreSR(active ? state.hooks.pre_sr : nullptr, call, pass))) return none;
   const uint64_t replacement = state.hooks.post_sr ? state.hooks.post_sr(call, pass) : 0;
   const uint64_t result_entry = replacement ? replacement : DB::Sr::OUTPUT;
   if (replacement)
      result = DB::FindTexture(call.device, replacement);
   if (!result || !result->resource) return none;
   if (info.has_multiple_render_targets) Draw::RunOriginal(call);

   const bool early_active = plan.early_scaling && CopyEarlyScaledOutput(call, inputs, *result, sr_out, out_rect, shader_hash);
   if (!early_active)
      CopySROutput(call, inputs, *result, sr_out, out_rect);

   state.source = inputs.color;
   state.result = result->resource;
   state.result_entry = result_entry;
   state.size = size;
   state.output_size = sr_out;
   state.out_origin = out_rect.origin;
   state.out_size = out_rect.size;
   state.material_texture_mip_bias = view->material_texture_mip_bias;
   state.early_scaling_active = early_active;
   g_early_scaling_status.store(early_active, std::memory_order_relaxed);
   SetEarlyScalingFallbackActive(early_active);
   device.MarkPass(PassMarker::Upscaling);
   g_active.store(true, std::memory_order_relaxed);
   if (!g_logged_active.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::SuperResolution: active ({}x{} -> {}x{}, {}{})", size.x, size.y, sr_out.x, sr_out.y,
         call.dispatch ? "CS" : "PS", early_active ? ", early-scaling" : "");
   return replaced;
}

Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Game::D3D12::Call& call)
{
   constexpr auto NONE = Game::DrawResult::None;
   constexpr auto REPLACED = Game::DrawResult::Replaced;
   if (!call.command_list || call.command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !call.device_data)
      return NONE;
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   const uint32_t shader_hash = call.hashes[size_t(stage)];
   std::scoped_lock lock(state.mutex);
   const auto it = state.candidates.find(shader_hash);
   if (it == state.candidates.end()) return NONE;
   const auto& info = it->second;
   InputsD3D12 inputs;
   if (!CollectD3D12(call, info, inputs)) return NONE;
   auto& device = *call.device_data;
   const bool fills_target = FillsTarget();
   const uint2 output = fills_target ? uint2{UINT(inputs.output_desc.Width), inputs.output_desc.Height} : device.GetResolutions().output;
   std::optional<ViewBuffer::View> view = ViewBuffer::Resolve(views, call.command_list, stage, shader_hash, output);
   if (!view) return NONE;
   const auto size = view->size;
   const D3D12_RESOURCE_STATES srv_state = call.dispatch ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   const D3D12_RESOURCE_STATES target_state = call.dispatch ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
   if (state.result_d3d12)
   {
      if (inputs.color.Get() != state.source_d3d12.Get() || state.size != size || inputs.output_desc.Format != state.result_d3d12->GetDesc().Format) return NONE;
      const auto cached = DB::FindTexture(call.device, state.result_entry);
      if (!cached || !cached->resource) return NONE;
      if (info.has_multiple_render_targets) Draw::RunOriginal(call);
      const ViewportRect out_rect = {.origin = state.out_origin, .size = state.out_size};
      if (!state.early_scaling_active || !IsScaledMirror(Resources::Mirrors::FindMirrorSummary(inputs.target.Get())))
      {
         if (!state.early_scaling_active || !CopyEarlyScaledOutput(call, inputs, target_state, *cached, state.output_size, out_rect, shader_hash))
            WriteSROutputD3D12(call, inputs, target_state, *cached, state.output_size, out_rect);
      }
      return REPLACED;
   }
   const uint2 src_origin = {UINT(std::max(view->view_rect_min.x, 0.f) + 0.5f), UINT(std::max(view->view_rect_min.y, 0.f) + 0.5f)};
   const ViewportRect native_out = GetSROutputRectD3D12(call, inputs, size, src_origin);
   const uint32_t dispatch_x = call.dispatch ? call.dispatch->x : 0;
   const uint32_t dispatch_y = call.dispatch ? call.dispatch->y : 0;
   const SRPlan plan = fills_target ? SRPlan{.valid = native_out.size.x && native_out.size.y, .output_size = output} : PlanSROutput(size, output, native_out.size, call.dispatch != nullptr, {UINT(inputs.source_desc.Width), inputs.source_desc.Height}, {UINT(inputs.output_desc.Width), inputs.output_desc.Height}, dispatch_x, dispatch_y);
   if (!plan.valid) return NONE;
   const uint2 sr_out = plan.output_size;
   const ViewportRect out_rect = fills_target ? ViewportRect{.origin = {}, .size = output} : native_out;
   {
      std::scoped_lock view_lock(views.mutex);
      views.current = *view;
   }
   device.SetRenderResolution(size, &view->camera);
   device.SetRenderRange(GetRenderSizeRange(size, output));
   ObserveDrsRuntime(size, output);
   const bool active = Effects::SR::IsActive();
   SyncTemporalAASamples(size, sr_out, active);
   if (!active && !Effects::FG::ShouldGenerate()) return NONE;
   auto mv = DB::GetTexture(call.device, DB::Scene::MOTION_VECTORS, size.x, size.y, DXGI_FORMAT_R32G32_FLOAT,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
   if (!mv) return NONE;
   // Copy depth and velocity so the compute decode pass and FG read them from managed copies in a shader-resource state.
   DB::TagResource(call.command_list, DB::Scene::DEPTH, inputs.depth.Get(), srv_state, DB::Tag::Copy);
   DB::TagResource(call.command_list, UE_VELOCITY, inputs.velocity.Get(), srv_state, DB::Tag::Copy);
   if (!Draw::D3D12::DispatchCompute(call.command_list, {
                                                           .name = "UE_MotionDecode",
                                                           .shader = CS,
                                                           .outputs = {DB::Scene::MOTION_VECTORS},
                                                           .groups = {(size.x + 7) / 8, (size.y + 7) / 8},
                                                        }))
      return NONE;
   DB::TagResource(call.command_list, DB::Scene::MOTION_VECTORS);
   ComPtr<ID3D12Resource> sr_color = inputs.color;
   D3D12_RESOURCE_STATES sr_color_state = srv_state;
   if (src_origin.x || src_origin.y)
   {
      const D3D12_RESOURCE_DESC depth_desc = inputs.depth->GetDesc();
      auto cropped_color = DB::GetTexture(call.device, UE_SR_COLOR, size.x, size.y, inputs.source_desc.Format, D3D12_RESOURCE_FLAG_NONE);
      auto cropped_depth = DB::GetTexture(call.device, UE_SR_DEPTH, size.x, size.y, depth_desc.Format, D3D12_RESOURCE_FLAG_NONE);
      if (!cropped_color || !cropped_depth)
         return NONE;
      CopySROutputD3D12(call.command_list, cropped_color->resource.Get(), cropped_color->state, inputs.color.Get(), srv_state,
         {std::min(size.x, UINT(inputs.source_desc.Width) - src_origin.x), std::min(size.y, inputs.source_desc.Height - src_origin.y)}, src_origin, {});
      CopySROutputD3D12(call.command_list, cropped_depth->resource.Get(), cropped_depth->state, inputs.depth.Get(), srv_state,
         {std::min(size.x, UINT(depth_desc.Width) - src_origin.x), std::min(size.y, depth_desc.Height - src_origin.y)}, src_origin, {});
      sr_color = cropped_color->resource;
      sr_color_state = cropped_color->state;
      DB::TagResource(call.command_list, DB::Scene::DEPTH, cropped_depth->resource.Get(), cropped_depth->state, DB::Tag::Reference);
   }
   DB::TagResource(call.command_list, DB::Sr::COLOR, sr_color.Get(), sr_color_state, DB::Tag::Reference);
   auto result = DB::GetTexture(call.device, DB::Sr::OUTPUT, sr_out.x, sr_out.y, inputs.output_desc.Format,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
   if (!result) return NONE;
   DB::TagResource(call.command_list, DB::Sr::OUTPUT);
   const PassD3D12 pass = {.render_size = size, .output_size = sr_out, .color = sr_color.Get(), .color_state = sr_color_state, .output = result->resource.Get()};
   if (!Effects::SR::Draw(call.command_list, RunPreSR(active ? state.hooks.pre_sr_d3d12 : nullptr, call, pass))) return NONE;
   const uint64_t replacement = state.hooks.post_sr_d3d12 ? state.hooks.post_sr_d3d12(call, pass) : 0;
   const uint64_t result_entry = replacement ? replacement : DB::Sr::OUTPUT;
   const auto updated_result = DB::FindTexture(call.device, result_entry);
   if (!updated_result || !updated_result->resource) return NONE;
   if (info.has_multiple_render_targets) Draw::RunOriginal(call);

   const bool early_active = plan.early_scaling && CopyEarlyScaledOutput(call, inputs, target_state, *updated_result, sr_out, out_rect, shader_hash);
   if (!early_active)
      WriteSROutputD3D12(call, inputs, target_state, *updated_result, sr_out, out_rect);

   state.source_d3d12 = inputs.color;
   state.result_d3d12 = updated_result->resource;
   state.result_entry = result_entry;
   state.size = size;
   state.output_size = sr_out;
   state.out_origin = out_rect.origin;
   state.out_size = out_rect.size;
   state.material_texture_mip_bias = view->material_texture_mip_bias;
   state.early_scaling_active = early_active;
   g_early_scaling_status.store(early_active, std::memory_order_relaxed);
   SetEarlyScalingFallbackActive(early_active);
   device.MarkPass(PassMarker::Upscaling);
   g_active.store(true, std::memory_order_relaxed);
   if (!g_logged_active.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::SuperResolution: active ({}x{} -> {}x{}, {} D3D12{})", size.x, size.y, sr_out.x, sr_out.y,
         call.dispatch ? "CS" : "PS", early_active ? ", early-scaling" : "");
   return REPLACED;
}

Game::DrawResult TryBypassUpscale(State& state, const Call& call)
{
   constexpr auto none = Game::DrawResult::None;
   if (!g_after_tonemap.load(std::memory_order_relaxed) || call.dispatch || !IsFullscreenDraw(call.draw) || !call.device_data)
      return none;
   {
      std::scoped_lock lock(state.mutex);
      if (!state.early_scaling_active || state.bypassed_upscale)
         return none;
   }

   ComPtr<ID3D11RenderTargetView> rtv0, rtv1;
   ID3D11RenderTargetView* rtvs[2]{};
   call.context->OMGetRenderTargets(2, rtvs, nullptr);
   rtv0.Attach(rtvs[0]);
   rtv1.Attach(rtvs[1]);
   if (!rtv0 || rtv1)
      return none;

   ComPtr<ID3D11Resource> dst_res;
   rtv0->GetResource(&dst_res);
   ComPtr<ID3D11Texture2D> dst_tex;
   if (FAILED(dst_res.As(&dst_tex)))
      return none;
   D3D11_TEXTURE2D_DESC dst_desc{};
   dst_tex->GetDesc(&dst_desc);
   const uint2 output = call.device_data->GetResolutions().output;
   if (!SizeMatchesPadded({dst_desc.Width, dst_desc.Height}, output))
      return none;
   // A pass drawing into a scaled mirror isn't the upscale
   if (IsScaledMirror(Resources::Mirrors::FindMirrorSummary(dst_res.Get())))
      return none;

   ComPtr<ID3D11BlendState> blend;
   call.context->OMGetBlendState(&blend, nullptr, nullptr);
   if (blend)
   {
      D3D11_BLEND_DESC blend_desc{};
      blend->GetDesc(&blend_desc);
      if (blend_desc.RenderTarget[0].BlendEnable)
         return none;
   }

   ComPtr<ID3D11ShaderResourceView> srv;
   call.context->PSGetShaderResources(0, 1, &srv);
   if (!srv)
      return none;
   ComPtr<ID3D11Resource> src_res;
   srv->GetResource(&src_res);
   if (!Resources::Mirrors::FindOriginal(src_res.Get()))
      return none;
   const auto summary = Resources::Mirrors::FindMirrorSummary(src_res.Get());
   if (!IsScaledMirror(summary))
      return none;
   if (!SizeMatchesPadded({summary->mirror_info.width, summary->mirror_info.height}, output))
      return none;
   UINT viewport_count = 1;
   D3D11_VIEWPORT viewport{};
   call.context->RSGetViewports(&viewport_count, &viewport);
   if (viewport_count && !IsWholeTarget({viewport.TopLeftX, viewport.TopLeftY, viewport.Width, viewport.Height}, {dst_desc.Width, dst_desc.Height}))
      return none;
   if (Draw::D3D11::Copy(call.context, srv.Get(), rtv0.Get()))
   {
      std::scoped_lock lock(state.mutex);
      state.bypassed_upscale = true;
      return Game::DrawResult::Replaced;
   }
   return none;
}

Game::DrawResult TryBypassUpscale(State& state, const Game::D3D12::Call& call)
{
   constexpr auto none = Game::DrawResult::None;
   if (!g_after_tonemap.load(std::memory_order_relaxed) || call.dispatch || !IsFullscreenDraw(call.draw) || !call.device_data)
      return none;
   {
      std::scoped_lock lock(state.mutex);
      if (!state.early_scaling_active || state.bypassed_upscale)
         return none;
   }

   const auto dst_res = DB::D3D12::FindBoundRTV(call.command_list, 0);
   if (!dst_res || DB::D3D12::FindBoundRTV(call.command_list, 1))
      return none;
   const D3D12_RESOURCE_DESC dst_desc = dst_res->GetDesc();
   const uint2 output = call.device_data->GetResolutions().output;
   if (!SizeMatchesPadded({UINT(dst_desc.Width), dst_desc.Height}, output))
      return none;
   if (IsScaledMirror(Resources::Mirrors::FindMirrorSummary(dst_res.Get())))
      return none;

   const auto* pipeline = Shaders::Variants::D3D12::GetBoundPipeline(call.command_list).tracked;
   const auto graphics = pipeline && pipeline->desc ? Shaders::Database::D3D12::GetGraphicsState(*pipeline->desc) : std::nullopt;
   if (!graphics || graphics->blend.RenderTarget[0].BlendEnable)
      return none;

   const auto srv = DB::D3D12::FindBoundSRV(call.command_list, ShaderStage::Pixel, 0);
   if (!srv || !srv->resource)
      return none;
   if (!Resources::Mirrors::FindOriginal(srv->resource.Get()))
      return none;
   const auto summary = Resources::Mirrors::FindMirrorSummary(srv->resource.Get());
   if (!IsScaledMirror(summary))
      return none;
   if (!SizeMatchesPadded({summary->mirror_info.width, summary->mirror_info.height}, output))
      return none;
   if (const auto viewport = Draw::D3D12::GetViewport(call.command_list, 0);
      viewport && !IsWholeTarget({viewport->TopLeftX, viewport->TopLeftY, viewport->Width, viewport->Height}, {UINT(dst_desc.Width), dst_desc.Height}))
      return none;
   if (Draw::D3D12::Copy(call.command_list, dst_res.Get(), srv->resource.Get(),
          {.destination_state = D3D12_RESOURCE_STATE_RENDER_TARGET, .source_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE}))
   {
      std::scoped_lock lock(state.mutex);
      state.bypassed_upscale = true;
      return Game::DrawResult::Replaced;
   }
   return none;
}

bool ReadsRenderPosition(uint16_t version, ShaderStage stage, std::span<const uint8_t> container)
{
   if (version < 409 || stage != ShaderStage::Pixel)
      return false;
   auto inputs = Shaders::Container::GetSignature(container).inputs;
   std::erase_if(inputs, [](const Shaders::Container::Element& input) { return input.used == 0; });
   if (!std::ranges::contains(inputs, "SV_POSITION", &Shaders::Container::Element::semantic))
      return false;
   if (inputs.size() == 1)
      return version >= 411;
   // Motion blur: the dithered velocity tile lookup
   const auto has_float = [code = Shaders::Container::GetProgramCode(container)](float value) {
      for (size_t i = 0; i + sizeof(value) <= code.size(); i += sizeof(value))
      {
         if (std::memcmp(code.data() + i, &value, sizeof(value)) == 0)
            return true;
      }
      return false;
   };
   return std::ranges::contains(inputs, "TEXCOORD", &Shaders::Container::Element::semantic) && has_float(52.9829189f) && has_float(1.f / 16.f);
}

void Present(State& state, DeviceData& device)
{
   std::scoped_lock lock(state.mutex);
   const bool has_result = state.result != nullptr || state.result_d3d12 != nullptr;
   g_active.store(has_result, std::memory_order_relaxed);
   g_after_tonemap.store(false, std::memory_order_relaxed);
   if (has_result)
   {
      // TAAU already applies View.MaterialTextureMipBias; keep 16x AF without adding extra LOD bias on top.
      // Without TAAU (UE 4.0-4.18 or <50% early scaling), fall back to Core's SR LOD bias (log2(render/output) - 1).
      const bool taau_active = Console::Get<int32_t>(L"r.TemporalAA.Upsampling").value_or(0) != 0;
      Resources::Samplers::SetLodBias(device.device, taau_active ? std::optional(0.f) : std::nullopt);
   }
   else
   {
      Resources::Samplers::SetLodBias(device.device, std::nullopt);
      SyncTemporalAASamples({}, {}, false);
      SetEarlyScalingFallbackActive(false);
      g_early_scaling_status.store(false, std::memory_order_relaxed);
   }
   state.early_scaling_active = false;
   state.bypassed_upscale = false;
   state.source.Reset();
   state.result.Reset();
   state.source_d3d12.Reset();
   state.result_d3d12.Reset();
}

std::string GetStatus()
{
   const uint32_t count = g_tracked_candidates.load(std::memory_order_relaxed);
   if (g_active.load(std::memory_order_relaxed))
      return std::format("Active ({} candidates{})", count,
         g_early_scaling_status.load(std::memory_order_relaxed) ? ", early-scaling" : "");
   if (count > 0)
      return std::format("Tracking ({} candidates)", count);
   return "Waiting";
}

void TagHudless(const Call& call)
{
   g_after_tonemap.store(true, std::memory_order_relaxed);
   if (!Effects::FG::ShouldGenerate()) return;
   if (call.dispatch)
   {
      ComPtr<ID3D11UnorderedAccessView> view;
      call.context->CSGetUnorderedAccessViews(0, 1, &view);
      if (!view) return;
      ComPtr<ID3D11Resource> resource;
      view->GetResource(&resource);
      DB::TagResource(call.context, DB::Fg::HUDLESS, resource.Get(), DB::Tag::Copy);
   }
   else
      DB::TagBoundRTV(call.context, 0, DB::Fg::HUDLESS, DB::Tag::Copy);
}

void TagHudless(const Game::D3D12::Call& call)
{
   g_after_tonemap.store(true, std::memory_order_relaxed);
   if (!Effects::FG::ShouldGenerate()) return;
   if (call.dispatch)
   {
      if (const ComPtr<ID3D12Resource> resource = DB::D3D12::FindBoundUAV(call.command_list, ShaderStage::Compute, 0))
         DB::TagResource(call.command_list, DB::Fg::HUDLESS, resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, DB::Tag::Copy);
   }
   else
      DB::TagBoundRTV(call.command_list, 0, DB::Fg::HUDLESS, DB::Tag::Copy);
}
} // namespace SuperResolution
} // namespace UE
} // namespace Engine
} // namespace Luma
