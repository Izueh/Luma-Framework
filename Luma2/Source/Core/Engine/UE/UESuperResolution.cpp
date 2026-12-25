#include "Engine/UE/SuperResolution.hpp"

#include "Engine/UE/CombineLUT.hpp"
#include "Engine/UE/Resolution.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "System/MemoryScan.hpp"
#include "Utils/Hash.hpp"
#include "../../../../../Source/External/WDK/includes/d3d11TokenizedProgramFormat.hpp"

#include <atomic>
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

// State
std::atomic<uint32_t> g_tracked_candidates = 0;
std::atomic<bool> g_active = false;
std::atomic<bool> g_logged_active = false;

// Helpers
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

float GetTAAShaderConfidence(const std::byte* code, size_t size)
{
   const uint32_t* code_u32 = reinterpret_cast<const uint32_t*>(code);
   const size_t size_u32 = size / sizeof(uint32_t);

   // 1. Scan for Opcodes
   size_t min_max_count = 0;
   bool has_gather4 = false;
   bool has_lds_op = false;

   bool has_1_5 = false;
   bool has_2_5 = false;
   bool has_ycocg = false;

   size_t offset = 0;

   while (offset < size_u32)
   {
      const uint32_t token = code_u32[offset];
      const uint32_t opcode = DECODE_D3D10_SB_OPCODE_TYPE(token);
      uint32_t len = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);
      len = len == 0 ? 1 : len; // Safety

      if (offset + len > size_u32)
         break;

      switch (opcode)
      {
      case D3D10_SB_OPCODE_MIN:
      case D3D10_SB_OPCODE_MAX:
         min_max_count++;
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
      default:
         break;
      }

      // Scan for Immediate Constants in this instruction
      // Start after the opcode token(s)
      size_t operand_offset = 1;
      if (DECODE_IS_D3D10_SB_OPCODE_EXTENDED(token))
      {
         operand_offset = 2;
      }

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
                  if (values[i] == 2.5f)
                     has_2_5 = true;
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

      offset += len;
   }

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

   if (has_1_5 && has_2_5)
   {
      score += 40.0f;
   }

   if (has_ycocg)
   {
      score += 40.0f;
   }

   return score;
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

   float confidence = GetTAAShaderConfidence(code, size);
   if (confidence < 60.0f)
   {
      Log::Info("UE4 TAA Shader detection for shader {:#08X} failed with confidence: {:.2f}%", shader_hash, confidence);
      return false;
   }
   Log::Info("UE4 TAA Shader detection for shader {:#08X} succeeded with confidence: {:.2f}%", shader_hash, confidence);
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

bool Collect(const Call& call, Inputs& inputs)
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
   return colors >= 2 && inputs.depth && inputs.velocity;
}

uint2 GetSROutputSize(const Call& call, const Inputs& inputs, uint2 render)
{
   const auto& src = inputs.source_desc;
   const auto& dst = inputs.output_desc;
   if (inputs.velocity_size != inputs.depth_size || render.x > inputs.depth_size.x || render.y > inputs.depth_size.y) return {};
   if (render.x > src.Width || render.y > src.Height || render.x > dst.Width || render.y > dst.Height) return {};
   if (call.dispatch)
      return src.Width == dst.Width && src.Height == dst.Height ? render : uint2{dst.Width, dst.Height};
   UINT count = 1;
   D3D11_VIEWPORT viewport{};
   call.context->RSGetViewports(&count, &viewport);
   if (!count) return {dst.Width, dst.Height};
   if (viewport.TopLeftX || viewport.TopLeftY || viewport.Width < 1 || viewport.Height < 1) return {};
   return {std::min(dst.Width, UINT(viewport.Width + 0.5f)), std::min(dst.Height, UINT(viewport.Height + 0.5f))};
}

void CopySROutput(const Call& call, const Inputs& inputs, ID3D11Texture2D* source, uint2 size)
{
   const D3D11_BOX area{0, 0, 0, size.x, size.y, 1};
   call.context->CopySubresourceRegion(inputs.target.Get(), 0, 0, 0, 0, source, 0, &area);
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
   return colors >= 2 && inputs.depth && inputs.velocity;
}

uint2 GetSROutputSizeD3D12(const Game::D3D12::Call& call, const InputsD3D12& inputs, uint2 render)
{
   const auto& src = inputs.source_desc;
   const auto& dst = inputs.output_desc;
   if (inputs.velocity_size != inputs.depth_size || render.x > inputs.depth_size.x || render.y > inputs.depth_size.y) return {};
   if (render.x > UINT(src.Width) || render.y > src.Height || render.x > UINT(dst.Width) || render.y > dst.Height) return {};
   if (call.dispatch)
      return src.Width == dst.Width && src.Height == dst.Height ? render : uint2{UINT(dst.Width), dst.Height};
   const auto viewport = Draw::D3D12::GetViewport(call.command_list, 0);
   if (!viewport) return {UINT(dst.Width), dst.Height};
   if (viewport->TopLeftX || viewport->TopLeftY || viewport->Width < 1.f || viewport->Height < 1.f) return {};
   return {std::min(UINT(dst.Width), UINT(viewport->Width + 0.5f)), std::min(dst.Height, UINT(viewport->Height + 0.5f))};
}

void CopySROutputD3D12(ID3D12GraphicsCommandList* command_list, ID3D12Resource* target, D3D12_RESOURCE_STATES target_state, ID3D12Resource* source,
   D3D12_RESOURCE_STATES source_state, uint2 size)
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
   const D3D12_BOX area{0, 0, 0, size.x, size.y, 1};
   command_list->CopyTextureRegion(&to, 0, 0, 0, &from, &area);
   for (UINT i = 0; i < count; ++i)
      std::swap(pre[i].Transition.StateBefore, pre[i].Transition.StateAfter);
   if (count)
      command_list->ResourceBarrier(count, pre.data());
}
} // namespace

void Register()
{
   constexpr std::pair<std::string_view, std::string_view> pixel[] = {{"CS", "0"}}, compute[] = {{"CS", "1"}};
   Shaders::Files::AddCustom({.name = "UE_MotionPS", .file = MOTION, .target = "ps_5_0", .defines = pixel});
   Shaders::Files::AddCustom({.name = "UE_MotionCS", .file = MOTION, .target = "cs_5_0", .defines = compute});
   Resources::Database::RegisterRuntimeTexture("ue_velocity", Resources::Database::Invalidation::SwapchainResize | Resources::Database::Invalidation::RenderResolutionChange);
}

void Track(State& state, uint32_t hash, std::span<const uint8_t> code)
{
   TAAShaderInfo info{};
   const auto* bytes = reinterpret_cast<const std::byte*>(code.data());
   if (!IsUE4TAACandidate(bytes, code.size(), hash, info))
      return;
   if (!FindShaderInfo(bytes, code.size(), info) ||
      info.clip_to_prev_clip_start_index < 0 || size_t(info.clip_to_prev_clip_start_index) + 4 > info.declared_cbuffer_size || info.global_buffer_register_index < 0 ||
      info.global_buffer_register_index >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT)
   {
      Log::Warning("UE::SuperResolution: TAA candidate 0x{:08X} skipped (could not locate view cbuffer/ClipToPrevClip)", hash);
      return;
   }
   bool inserted = false;
   {
      std::scoped_lock lock(state.mutex);
      inserted = state.candidates.emplace(hash, info).second;
   }
   if (inserted)
   {
      g_tracked_candidates.fetch_add(1, std::memory_order_relaxed);
      Log::Info("UE::SuperResolution: tracked TAA shader 0x{:08X} (cb{}, clip_to_prev={}, mrt={})",
         hash, info.global_buffer_register_index, info.clip_to_prev_clip_start_index, info.has_multiple_render_targets);
   }
}

Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Call& call)
{
   constexpr auto none = Game::DrawResult::None;
   constexpr auto replaced = Game::DrawResult::Replaced;
   std::scoped_lock lock(state.mutex);
   const auto it = state.candidates.find(call.hashes[size_t(call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel)]);
   if (it == state.candidates.end() || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return none;
   const auto& info = it->second;
   Inputs inputs;
   if (!Collect(call, inputs)) return none;
   ComPtr<ID3D11Buffer> buffer;
   if (call.dispatch)
      call.context->CSGetConstantBuffers(info.global_buffer_register_index, 1, &buffer);
   else
      call.context->PSGetConstantBuffers(info.global_buffer_register_index, 1, &buffer);
   auto& device = *call.device_data;
   const auto output = device.GetResolutions().output;
   auto view = ViewBuffer::Resolve(views, buffer.Get(), info.clip_to_prev_clip_start_index, output);
   if (!view) return none;
   const auto size = view->size;
   // UE owns the screen percentage. A temporal upscale to another viewport must still run natively.
   if (GetSROutputSize(call, inputs, size) != size) return none;
   if (state.result)
   {
      D3D11_TEXTURE2D_DESC prior{};
      state.result->GetDesc(&prior);
      if (inputs.color != state.source || state.size != size || inputs.output_desc.Format != prior.Format) return none;
      if (info.has_multiple_render_targets) Draw::RunOriginal(call);
      CopySROutput(call, inputs, state.result.Get(), size);
      return replaced;
   }
   {
      std::scoped_lock view_lock(views.mutex);
      views.current = *view;
   }
   device.SetRenderResolution(size, &view->camera);
   device.SetRenderRange(GetRenderSizeRange(size, output));
   const bool active = Effects::SR::IsActive();
   SyncTemporalAASamples(size, size, active);
   if (!active && !Effects::FG::ShouldGenerate()) return none;
   auto mv = DB::GetTexture(call.device, DB::Scene::MOTION_VECTORS, size.x, size.y, DXGI_FORMAT_R32G32_FLOAT,
      D3D11_BIND_SHADER_RESOURCE | (call.dispatch ? D3D11_BIND_UNORDERED_ACCESS : D3D11_BIND_RENDER_TARGET));
   if (!mv) return none;
   ID3D11SamplerState* const sampler = DB::GetSampler(call.device, Resources::Bindings::StaticSampler::PointClamp);
   if (!sampler) return none;
   if (!(call.dispatch ? DecodeMotionVectorsCS(call, inputs, *mv, sampler, size) : DecodeMotionVectorsPS(call, inputs, *mv, sampler, size))) return none;
   ComPtr<ID3D11Resource> depth;
   inputs.depth->GetResource(&depth);
   DB::TagResource(call.context, DB::Scene::DEPTH, depth.Get());
   DB::TagResource(call.context, DB::Scene::MOTION_VECTORS);
   DB::TagResource(call.context, DB::Sr::COLOR, inputs.color.Get());
   auto result = DB::GetTexture(call.device, DB::Sr::OUTPUT, size.x, size.y, inputs.output_desc.Format,
      D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS);
   if (!result) return none;
   DB::TagResource(call.context, DB::Sr::OUTPUT);
   if (!Effects::SR::Draw(call.context, {.output_size = size, .render_size = size})) return none;
   if (info.has_multiple_render_targets) Draw::RunOriginal(call);
   CopySROutput(call, inputs, result->resource.Get(), size);
   state.source = inputs.color;
   state.result = result->resource;
   state.size = size;
   device.MarkPass(PassMarker::Upscaling);
   g_active.store(true, std::memory_order_relaxed);
   if (!g_logged_active.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::SuperResolution: active ({}x{}, {})", size.x, size.y, call.dispatch ? "CS" : "PS");
   return replaced;
}

Game::DrawResult DrawPass(State& state, ViewBuffer::State& views, const Game::D3D12::Call& call)
{
   constexpr auto NONE = Game::DrawResult::None;
   constexpr auto REPLACED = Game::DrawResult::Replaced;
   if (!call.command_list || call.command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !call.device_data)
      return NONE;
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   std::scoped_lock lock(state.mutex);
   const auto it = state.candidates.find(call.hashes[size_t(stage)]);
   if (it == state.candidates.end()) return NONE;
   const auto& info = it->second;
   InputsD3D12 inputs;
   if (!CollectD3D12(call, info, inputs)) return NONE;
   auto& device = *call.device_data;
   const auto output = device.GetResolutions().output;
   auto view = ViewBuffer::Resolve(views, call.command_list, stage, uint32_t(info.global_buffer_register_index),
      uint32_t(info.declared_cbuffer_size * 16), info.clip_to_prev_clip_start_index, output);
   if (!view) return NONE;
   const auto size = view->size;
   if (GetSROutputSizeD3D12(call, inputs, size) != size) return NONE;
   const D3D12_RESOURCE_STATES srv_state = call.dispatch ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
   const D3D12_RESOURCE_STATES target_state = call.dispatch ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET;
   if (state.result_d3d12)
   {
      if (inputs.color.Get() != state.source_d3d12.Get() || state.size != size || inputs.output_desc.Format != state.result_d3d12->GetDesc().Format) return NONE;
      const auto cached = DB::FindTexture(call.device, DB::Sr::OUTPUT);
      if (!cached || !cached->resource) return NONE;
      if (info.has_multiple_render_targets) Draw::RunOriginal(call);
      CopySROutputD3D12(call.command_list, inputs.target.Get(), target_state, cached->resource.Get(), cached->state, size);
      return REPLACED;
   }
   {
      std::scoped_lock view_lock(views.mutex);
      views.current = *view;
   }
   device.SetRenderResolution(size, &view->camera);
   device.SetRenderRange(GetRenderSizeRange(size, output));
   const bool active = Effects::SR::IsActive();
   SyncTemporalAASamples(size, size, active);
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
   DB::TagResource(call.command_list, DB::Sr::COLOR, inputs.color.Get(), srv_state, DB::Tag::Reference);
   auto result = DB::GetTexture(call.device, DB::Sr::OUTPUT, size.x, size.y, inputs.output_desc.Format,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
   if (!result) return NONE;
   DB::TagResource(call.command_list, DB::Sr::OUTPUT);
   if (!Effects::SR::Draw(call.command_list, {.output_size = size, .render_size = size})) return NONE;
   const auto updated_result = DB::FindTexture(call.device, DB::Sr::OUTPUT);
   if (!updated_result || !updated_result->resource) return NONE;
   if (info.has_multiple_render_targets) Draw::RunOriginal(call);
   CopySROutputD3D12(call.command_list, inputs.target.Get(), target_state, updated_result->resource.Get(), updated_result->state, size);
   state.source_d3d12 = inputs.color;
   state.result_d3d12 = updated_result->resource;
   state.size = size;
   device.MarkPass(PassMarker::Upscaling);
   g_active.store(true, std::memory_order_relaxed);
   if (!g_logged_active.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::SuperResolution: active ({}x{}, {} D3D12)", size.x, size.y, call.dispatch ? "CS" : "PS");
   return REPLACED;
}

void Present(State& state, DeviceData& device)
{
   std::scoped_lock lock(state.mutex);
   const bool has_result = state.result != nullptr || state.result_d3d12 != nullptr;
   g_active.store(has_result, std::memory_order_relaxed);
   if (has_result)
   {
      const auto output = device.GetResolutions().output;
      Resources::Samplers::SetLodBias(device.device, std::min(std::log2(float(state.size.y) / float(output.y)) - 1.f, 0.f));
   }
   else
   {
      Resources::Samplers::SetLodBias(device.device, std::nullopt);
      SyncTemporalAASamples({}, {}, false);
   }
   state.source.Reset();
   state.result.Reset();
   state.source_d3d12.Reset();
   state.result_d3d12.Reset();
}

std::string GetStatus()
{
   const uint32_t count = g_tracked_candidates.load(std::memory_order_relaxed);
   if (g_active.load(std::memory_order_relaxed))
      return std::format("Active ({} candidates)", count);
   if (count > 0)
      return std::format("Tracking ({} candidates)", count);
   return "Waiting";
}

void TagHudless(const Call& call)
{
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
