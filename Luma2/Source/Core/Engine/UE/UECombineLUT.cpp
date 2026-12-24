#include "Engine/UE/CombineLUT.hpp"

#include "Display/DisplayMode.hpp"
#include "Engine/UE/ConsoleManager.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Utils/Hash.hpp"
#include "../../../../../Source/External/WDK/includes/d3d11TokenizedProgramFormat.hpp"

#include <atomic>
#include <bit>
#include <cstring>
#include <format>

namespace Luma {
namespace Engine {
namespace UE {
uint64_t RegisterShader(uint32_t key, std::string_view file, std::string_view entry, bool compute, ShaderDefines defines, std::string_view game_define)
{
   auto name = std::format("Unreal_{:08X}", key);
   if (!game_define.empty())
      defines.emplace_back(game_define, "1");
   std::vector<std::pair<std::string_view, std::string_view>> views(defines.begin(), defines.end());
   Shaders::Files::AddCustom({.name = name, .file = file, .target = compute ? "cs_5_0" : "ps_5_0", .entry = entry, .defines = views});
   return Utils::Hash::Name(name);
}

bool BindShader(const Game::D3D11::Call& call, uint64_t hash, ShaderStage stage)
{
   const auto* live = Resources::Database::D3D11::GetShader(call.device, hash);
   if (!live || !live->compiled)
      return false;
   Shaders::D3D11::Bind(call.context, stage, live->object.Get());
   Resources::Database::D3D11::BindRequested(call.context, stage, *live->compiled, {});
   return true;
}

Game::DrawResult ReplacePixelShader(const Game::D3D11::Call& call, uint64_t hash)
{
   Draw::D3D11::StateStack saved;
   Draw::D3D11::Save(call.context, saved);
   if (!BindShader(call, hash, ShaderStage::Pixel))
      return Game::DrawResult::None;
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, saved);
   return Game::DrawResult::Replaced;
}

namespace CombineLUT {
struct Capture
{
   Microsoft::WRL::ComPtr<ID3D11Resource> source;
   std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, 3> buffers;
   std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 5> textures;
   std::array<Microsoft::WRL::ComPtr<ID3D11SamplerState>, 5> samplers;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output;
   uint64_t program = 0;
   UINT size = 0;
   bool flat = false;
   bool pending_rebuild = true;
   uint8_t built_mode = 0;
};

namespace {
// Constants
constexpr uint32_t FALLBACK = 0xCF000000;

// Types
using Call = Game::D3D11::Call;
using Microsoft::WRL::ComPtr;

// Stock UE4 register and component mask for "WhiteTemp" and "OutputDevice".
// Parameters added in between the stock ones shift them, so if they aren't where expected, the game modified the LUT builder.
struct StockLUTAnchors
{
   uint32_t white_temp_register, white_temp_mask, output_device_register, output_device_mask;
};

// State
std::atomic<bool> g_use_legacy_hdr = false;
std::atomic<uint64_t> g_rebuild_generation = 0;
std::atomic<uint32_t> g_tracked_builders = 0;
std::atomic<uint32_t> g_non_stock_builders = 0;
std::atomic<uint64_t> g_rebuild_count = 0;
std::atomic<uint8_t> g_last_mode = 0; // 0 = waiting, 1 = direct, 2 = legacy, 3 = disabled
std::atomic<bool> g_initialized = false;
std::atomic<bool> g_logged_direct_builder = false;

// Helpers
constexpr std::optional<StockLUTAnchors> GetStockLUTAnchors(uint16_t version)
{
   constexpr uint32_t x = D3D10_SB_OPERAND_4_COMPONENT_MASK_X;
   constexpr uint32_t y = D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
   constexpr uint32_t z = D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
   constexpr uint32_t w = D3D10_SB_OPERAND_4_COMPONENT_MASK_W;
   if (version < 408 || version > 427)
      return std::nullopt;
   if (version <= 413)
      return StockLUTAnchors{35, x, 40, w};
   if (version <= 418)
      return StockLUTAnchors{35, x, 56, z};
   if (version == 419)
      return StockLUTAnchors{36, x, 57, z};
   if (version <= 423)
      return StockLUTAnchors{44, x, 65, z};
   if (version <= 426)
      return StockLUTAnchors{44, y, 65, z};
   return StockLUTAnchors{44, z, 65, z};
}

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

uint64_t RegisterProgram(const Options& options, Permutation p)
{
   const bool legacy = IsGradingOnlyLegacyVersion(p.version);
   if (!legacy)
   {
      p.call_type = p.stage == Stage::Pixel ? CallType::LumaForceCompute : CallType::Luma;
      p.stage = Stage::Compute;
   }
   const auto raw = p.Defines();
   ShaderDefines defines(raw.begin(), raw.end());
   if (p.skip_temperature)
      defines.emplace_back("SKIP_TEMPERATURE", "1");
   defines.emplace_back("LUMA_UE_FIX_EARLY_LOG", HasUpgrade(options.upgrades, Upgrades::FixEarlyLog) ? "1" : "0");
   defines.emplace_back("LUMA_UE_FIX_LUT_OUTPUT_SCALE", HasUpgrade(options.upgrades, Upgrades::FixOutputScale) ? "1" : "0");
   defines.emplace_back("LUMA_UE_LOG_RANGE", std::to_string(GetLogRange(options.upgrades)));
   if (!IsShaderLUTSizeVariable(p.version) && !legacy)
      defines.emplace_back("LUMA_UE_LUT_SIZE", std::to_string(GetLUTSize(options.upgrades)));
   return RegisterShader(p.Key(), "UE/Luma_CombineLUT.hlsl", p.EntryPoint(), !legacy, std::move(defines), options.game_define);
}

uint64_t RegisterFallback(const Options& options, bool flat)
{
   ShaderDefines defines{
      {"DIMENSIONS_2D", flat ? "1" : "0"},
      {"LUMA_UE_FIX_LUT_OUTPUT_SCALE", HasUpgrade(options.upgrades, Upgrades::FixOutputScale) ? "1" : "0"},
      {"LUMA_UE_LUT_LOG_ZERO_OFFSET", options.version >= 416 || HasUpgrade(options.upgrades, Upgrades::FixEarlyLog) ? "1" : "0"},
      {"LUMA_UE_LOG_RANGE", std::to_string(GetLogRange(options.upgrades))}};
   return RegisterShader(FALLBACK + uint32_t(flat), "UE/Luma_UpgradeTonemapLUT.hlsl", "main", true, std::move(defines), options.game_define);
}

bool HasTriple(std::span<const uint8_t> code, uint32_t value)
{
   const std::array<uint32_t, 3> triple{value, value, value};
   for (size_t i = 0; i + sizeof(triple) <= code.size(); i += 4)
      if (!std::memcmp(code.data() + i, triple.data(), sizeof(triple)))
         return true;
   return false;
}

bool Describe(ID3D11Resource* source, bool& flat, UINT& size)
{
   ComPtr<ID3D11Texture3D> volume;
   if (SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&volume))))
   {
      D3D11_TEXTURE3D_DESC d{};
      volume->GetDesc(&d);
      if (d.Width != d.Height || d.Height != d.Depth)
         return false;
      size = d.Height;
      flat = false;
   }
   else
   {
      ComPtr<ID3D11Texture2D> texture;
      if (FAILED(source->QueryInterface(IID_PPV_ARGS(&texture))))
         return false;
      D3D11_TEXTURE2D_DESC d{};
      texture->GetDesc(&d);
      if (d.Width != d.Height * d.Height || d.ArraySize != 1)
         return false;
      size = d.Height;
      flat = true;
   }
   return size >= 16 && size <= 256;
}

bool Allocate(ID3D11Device* device, Capture& capture)
{
   constexpr UINT flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
   constexpr auto format = DXGI_FORMAT_R16G16B16A16_FLOAT;
   const auto n = capture.size;
   ComPtr<ID3D11Resource> resource;
   if (capture.flat)
   {
      D3D11_TEXTURE2D_DESC d{n * n, n, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, flags};
      ComPtr<ID3D11Texture2D> tex;
      if (FAILED(device->CreateTexture2D(&d, nullptr, &tex)))
         return false;
      resource = tex;
   }
   else
   {
      D3D11_TEXTURE3D_DESC d{n, n, n, 1, format, D3D11_USAGE_DEFAULT, flags};
      ComPtr<ID3D11Texture3D> tex;
      if (FAILED(device->CreateTexture3D(&d, nullptr, &tex)))
         return false;
      resource = tex;
   }
   return SUCCEEDED(device->CreateShaderResourceView(resource.Get(), nullptr, &capture.view)) &&
      SUCCEEDED(device->CreateUnorderedAccessView(resource.Get(), nullptr, &capture.output));
}

// UE reuses its dynamic globals buffers before the tonemapper runs. Keep GPU copies of the bound ranges.
bool Snapshot(const Call& call, Capture& capture)
{
   auto* context = call.context;
   ComPtr<ID3D11DeviceContext1> ranged;
   context->QueryInterface(IID_PPV_ARGS(&ranged));
   for (UINT i = 0; i < capture.buffers.size(); ++i)
   {
      ComPtr<ID3D11Buffer> buffer;
      UINT first = 0, count = 0;
      if (ranged)
      {
         if (call.dispatch)
            ranged->CSGetConstantBuffers1(i, 1, &buffer, &first, &count);
         else
            ranged->PSGetConstantBuffers1(i, 1, &buffer, &first, &count);
      }
      else if (call.dispatch)
         context->CSGetConstantBuffers(i, 1, &buffer);
      else
         context->PSGetConstantBuffers(i, 1, &buffer);
      if (!buffer)
      {
         capture.buffers[i].Reset();
         continue;
      }
      D3D11_BUFFER_DESC desc{};
      buffer->GetDesc(&desc);
      if (first * 16 >= desc.ByteWidth)
         return false;
      const UINT length = std::min(desc.ByteWidth - first * 16, count ? count * 16 : 65536u);
      D3D11_BUFFER_DESC copy{length, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
      D3D11_BUFFER_DESC prior{};
      if (capture.buffers[i])
         capture.buffers[i]->GetDesc(&prior);
      if (prior.ByteWidth != length && FAILED(call.device->CreateBuffer(&copy, nullptr, capture.buffers[i].ReleaseAndGetAddressOf())))
         return false;
      D3D11_BOX box{first * 16, 0, 0, first * 16 + length, 1, 1};
      context->CopySubresourceRegion(capture.buffers[i].Get(), 0, 0, 0, 0, buffer.Get(), 0, length == desc.ByteWidth ? nullptr : &box);
   }
   for (UINT i = 0; i < capture.textures.size(); ++i)
   {
      if (call.dispatch)
      {
         context->CSGetShaderResources(i, 1, capture.textures[i].ReleaseAndGetAddressOf());
         context->CSGetSamplers(i, 1, capture.samplers[i].ReleaseAndGetAddressOf());
      }
      else
      {
         context->PSGetShaderResources(i, 1, capture.textures[i].ReleaseAndGetAddressOf());
         context->PSGetSamplers(i, 1, capture.samplers[i].ReleaseAndGetAddressOf());
      }
   }
   return capture.buffers[0] != nullptr;
}
} // namespace

// "check_stock_layout" verifies the UE4 parameters past the leading registers are in their stock places (disable it for games with a custom layout branch),
// and "modified_layout" is set if they aren't, meaning the game modified its LUT builder.
std::optional<Permutation> DeterminePermutationFromBytecode(uint16_t version, Stage stage, const void* code, size_t size, bool check_stock_layout, bool* modified_layout, Layout layout)
{
   if (modified_layout)
      *modified_layout = false;
   // UE3 LUT builders are detected directly inside UE3HDR.cpp.
   if (version == 300 || !IsSupportedVersion(version) || !code || size % 4 != 0)
      return std::nullopt;

   auto word = [&](size_t i) { uint32_t v; std::memcpy(&v, static_cast<const uint8_t*>(code) + i * 4, 4); return v; };
   uint32_t textures_2d = 0, textures_3d = 0, output_dimension = 0;
   std::array<uint32_t, 3> threads{};
   bool volume_input = false;
   const bool uses_stable_parameters = version >= 500;
   const uint32_t output_device_register = version == 500 ? 34 : version <= 505 ? 40
                                                                                : 42;
   const bool uses_modern_parameters = version >= 508;
   bool reads_output_device = false;
   bool reads_lut_inv_max = false, reads_shaper = false, reads_inv_lut_size_minus_one = false;
   // In UE4, "MappingPolynomial" is the first $Globals parameter the LUT builder reads (its x is always read),
   // so the lowest register read minus its stock position gives how many registers were declared before the stock parameters.
   const bool may_have_leading_registers = Permutation::CanHaveLeadingRegisters(version);
   const uint32_t mapping_polynomial_register = version >= 420 ? 26 : version >= 419 ? 18
                                                                                     : 17;
   uint32_t lowest_read_register = UINT32_MAX;
   uint32_t lowest_read_register_mask = 0;
   uint32_t cb0_register_count = 0;
   std::array<uint32_t, 128> read_masks{};
   const bool grounded_raster = layout == Layout::Grounded && version == 427 && stage == Stage::Pixel;
   bool tests_grounded_output_device = false;
   // White balance multiplies "WhiteTemp" by 1.4388 / 1.438 (~1.000556), so the cbuffer read in that instruction is "WhiteTemp"
   uint32_t white_temp_register = UINT32_MAX, white_temp_mask = 0;
   for (size_t i = 0, words = size / 4; i < words;)
   {
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(word(i));
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(word(i));
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            return std::nullopt;
         length = word(i + 1);
      }
      if (length == 0 || length > words - i)
         return std::nullopt;
      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE || opcode == D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED)
      {
         if (length < 3 || DECODE_IS_D3D10_SB_OPCODE_EXTENDED(word(i)))
            return std::nullopt;
         const auto dimension = DECODE_D3D10_SB_RESOURCE_DIMENSION(word(i));
         const auto slot = word(i + 2);
         if (slot >= 16)
            return std::nullopt;
         if (opcode == D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED)
         {
            if (slot != 0)
               return std::nullopt;
            output_dimension = dimension;
         }
         else if (dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D)
            textures_2d |= 1u << slot;
         else if (dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D)
            textures_3d |= 1u << slot;
         else
            return std::nullopt;
      }
      // The declaration needs at least 4 DWORDs (opcode, operand, register index and system value). SV_RenderTargetArrayIndex identifies a volume LUT.
      else if (opcode == D3D10_SB_OPCODE_DCL_INPUT_PS_SIV && length >= 4)
         volume_input |= DECODE_D3D10_SB_NAME(word(i + length - 1)) == D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX;
      else if (opcode == D3D11_SB_OPCODE_DCL_THREAD_GROUP && length == 4)
         threads = {word(i + 1), word(i + 2), word(i + 3)};
      else if (opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && length == 4 && word(i + 2) == 0)
         cb0_register_count = word(i + 3);
      // Stock UE5's sRGB specialization does not bind OutputDevice.
      if ((uses_modern_parameters || (uses_stable_parameters && !reads_output_device)) && opcode != D3D10_SB_OPCODE_CUSTOMDATA)
      {
         VisitCb0Reads(word, i + 1, i + length, [&](uint32_t reg, uint32_t mask) {
            if (reg == output_device_register)
               reads_output_device |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_W) != 0;
            if (uses_modern_parameters)
            {
               if (reg == 36)
                  reads_lut_inv_max |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) != 0;
               if (reg == 43)
                  reads_shaper |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_Z) != 0;
               if (reg == 44)
                  reads_inv_lut_size_minus_one |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) != 0;
            }
         });
      }
      if (may_have_leading_registers && opcode != D3D10_SB_OPCODE_CUSTOMDATA && opcode != D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER)
      {
         bool white_balance_scale = false;
         for (size_t j = i + 1; j < i + length; ++j)
         {
            const float value = std::bit_cast<float>(word(j));
            white_balance_scale |= value > 1.00055f && value < 1.00056f;
         }
         VisitCb0Reads(word, i + 1, i + length, [&](uint32_t reg, uint32_t mask) {
            if (reg < lowest_read_register)
            {
               lowest_read_register = reg;
               lowest_read_register_mask = 0;
            }
            if (reg == lowest_read_register)
               lowest_read_register_mask |= mask;
            if (reg < read_masks.size())
               read_masks[reg] |= mask;
            tests_grounded_output_device |= grounded_raster && opcode == D3D10_SB_OPCODE_UGE &&
               reg == 66 && mask == D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
            if (white_balance_scale && white_temp_register == UINT32_MAX)
            {
               white_temp_register = reg;
               white_temp_mask = mask;
            }
         });
      }
      i += length;
   }

   const auto lut_count = uint8_t(std::popcount(textures_2d));
   const auto dimensions = stage == Stage::Compute
      ? (output_dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D ? Dimensions::Volume3D : Dimensions::Unwrapped2D)
      : (volume_input ? Dimensions::Volume3D : Dimensions::Unwrapped2D);
   // A stock ACES outer pass can use our no-grading Filmic permutation. It doesn't need the inner LUT.
   if (textures_3d && (!uses_modern_parameters || textures_2d))
      return std::nullopt;
   Permutation p{version, lut_count, dimensions, stage, Method::Filmic, uses_stable_parameters && !reads_output_device};
   if (may_have_leading_registers)
   {
      // A layout that starts before the stock one, or never reads "MappingPolynomial.x" first, isn't a shifted stock layout.
      if (lowest_read_register == UINT32_MAX || lowest_read_register < mapping_polynomial_register || (lowest_read_register_mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) == 0)
         return std::nullopt;
      const uint32_t leading_registers = lowest_read_register - mapping_polynomial_register;
      if (leading_registers > Permutation::max_leading_registers)
         return std::nullopt;
      p.leading_registers = uint8_t(leading_registers);

      // The LUT mixer reads "LUTWeights[0].x" (c27) and "OverlayColor.w" (c32), which come after all the stock globals
      if (IsGradingOnlyLegacyVersion(version) && check_stock_layout &&
         ((read_masks[27 + leading_registers] & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) == 0 || (read_masks[32 + leading_registers] & D3D10_SB_OPERAND_4_COMPONENT_MASK_W) == 0))
      {
         if (modified_layout)
            *modified_layout = true;
         return std::nullopt;
      }
      if (const auto anchors = GetStockLUTAnchors(version); anchors && check_stock_layout)
      {
         const uint32_t white_temp_register_shifted = anchors->white_temp_register + leading_registers;
         const uint32_t output_device_register_shifted = anchors->output_device_register + leading_registers;
         const bool stock_white_temp = white_temp_register == white_temp_register_shifted && (white_temp_mask & anchors->white_temp_mask) != 0;
         bool compatible_output_device = output_device_register_shifted < read_masks.size() && (read_masks[output_device_register_shifted] & anchors->output_device_mask) != 0;

         // UE 4.27 skips white balance at neutral settings. Only bUseMobileTonemapper (.y) is read from this register then.
         constexpr uint32_t white_balance_lanes = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z | D3D10_SB_OPERAND_4_COMPONENT_MASK_W;
         p.skip_temperature = version == 427 && white_temp_register == UINT32_MAX && (read_masks[white_temp_register_shifted] & white_balance_lanes) == 0;

         // Use the full stock declaration as an upper bound. FXC can trim unused registers from the end of b0.
         uint32_t stock_register_count = 67;
         if (version <= 412)
            stock_register_count = 41;
         else if (version == 413)
            stock_register_count = 42;
         else if (version == 414)
            stock_register_count = 58; // Includes ACESInversion.
         else if (version <= 418)
            stock_register_count = 57;
         else if (version == 419)
            stock_register_count = 59;
         // The compute coordinates in 4.24-4.25 fit in the last pixel register.
         if (stage == Stage::Compute && version >= 416 && version != 424 && version != 425)
            ++stock_register_count;
         bool compatible_buffer = cb0_register_count <= leading_registers + stock_register_count;
         if (version == 420 && (layout == Layout::Oak))
         {
            // Oak inserts HDR parameters at c66 and leaves the stock color scale and overlay unused.
            constexpr uint32_t xy = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
            constexpr uint32_t zw = D3D10_SB_OPERAND_4_COMPONENT_MASK_Z | D3D10_SB_OPERAND_4_COMPONENT_MASK_W;
            constexpr uint32_t yzw = D3D10_SB_OPERAND_4_COMPONENT_MASK_Y | zw;
            // Extra registers after the known layout do not affect the fields we read.
            compatible_buffer = stage == Stage::Compute && cb0_register_count >= leading_registers + 69 &&
               (read_masks[67 + leading_registers] & xy) == xy && (read_masks[68 + leading_registers] & zw) == zw &&
               (read_masks[42 + leading_registers] & yzw) == 0 && read_masks[43 + leading_registers] == 0;
         }
         if (grounded_raster)
         {
            // Grounded moves OutputDevice to c66.z. Match the raster layout used by the replacement.
            compatible_output_device = tests_grounded_output_device;
            compatible_buffer = leading_registers == 0 && cb0_register_count == 68;
         }

         // Ghostwire Tokyo adds a register before the compute coordinates. We derive coordinates from the dispatch ID.
         constexpr uint32_t xy = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
         if (version == 427 && stage == Stage::Compute && leading_registers == 0 &&
            cb0_register_count == 69 && read_masks[67] == 0 && read_masks[68] == xy)
            compatible_buffer = true;
         if ((!stock_white_temp && !p.skip_temperature) || !compatible_output_device || !compatible_buffer)
         {
            if (modified_layout)
               *modified_layout = true;
            return std::nullopt;
         }
      }
   }

   if (!p.IsValid() || (version >= 508 && (stage != Stage::Compute || dimensions != DefaultDimensions)) || lut_count > MaxGradingLUTCount || textures_2d != ((1u << lut_count) - 1) || (textures_3d && textures_3d != 1))
      return std::nullopt;
   if (stage == Stage::Compute && threads != std::array<uint32_t, 3>{p.ThreadGroupSize(), p.ThreadGroupSize(), dimensions == Dimensions::Volume3D ? p.ThreadGroupSize() : 1u})
      return std::nullopt;

   // The separate ACES inner LUT builder does not use these CombineLUT parameters.
   if (uses_modern_parameters && !(reads_lut_inv_max && reads_shaper && reads_inv_lut_size_minus_one))
      return std::nullopt;

   return p;
}

void Initialize(Options& options)
{
   if (!options.enabled || !IsSupportedVersion(options.version) || options.version < 400)
   {
      g_last_mode.store(3, std::memory_order_relaxed);
      Log::Info("UE::CombineLUT: skipped (enabled={}, version={})", options.enabled, options.version);
      return;
   }
   bool lut_size_upgraded = false;
   bool update_every_frame_set = false;
   if (options.version >= 408)
   {
      if (options.version <= 507)
         options.upgrades = Upgrades::FixOutputScale | Upgrades::ExtendLogRange;
#if LUMA_USE_DXP
      if (options.version <= 415)
         options.upgrades = options.upgrades | Upgrades::FixEarlyLog;
#endif
      const auto size = Console::Get<int32_t>(L"r.LUT.Size");
      if (size && *size > 0 && *size <= 256 && Console::Set(L"r.LUT.Size", int32_t(ImprovedLUTSize)))
      {
         options.upgrades = options.upgrades | Upgrades::ImprovePrecision;
         lut_size_upgraded = true;
      }
      if (options.version >= 503)
      {
         if (Console::FindVariable(L"r.LUT.UpdateEveryFrame").kind == Console::ValueKind::Bool)
            update_every_frame_set = Console::Set(L"r.LUT.UpdateEveryFrame", true);
         else
            update_every_frame_set = Console::Set(L"r.LUT.UpdateEveryFrame", int32_t(1));
      }
      options.fallback[0] = RegisterFallback(options, false);
      options.fallback[1] = RegisterFallback(options, true);
   }
   // Register the common set up front. Other dimensions and custom padding are requested on discovery.
   uint32_t registered = 0;
   ForEachPermutation(options.version, [&](const Permutation& p) {
      if (!p.leading_registers)
      {
         RegisterProgram(options, p);
         ++registered;
      }
   });
   g_initialized.store(true, std::memory_order_relaxed);
   Log::Info("UE::CombineLUT: initialized for UE {} (upgrades=0x{:X}, r.LUT.Size={}->{}, r.LUT.UpdateEveryFrame={}, permutations={}, fallback={})",
      options.version, uint32_t(options.upgrades), lut_size_upgraded ? "upgraded" : "unchanged",
      GetLUTSize(options.upgrades), update_every_frame_set ? "on" : "n/a", registered, options.version >= 408);
}

Match Detect(const Options& options, ShaderStage stage, std::span<const uint8_t> code)
{
   if (!options.enabled || !IsSupportedVersion(options.version) || options.version < 400 || code.empty() || (stage != ShaderStage::Pixel && stage != ShaderStage::Compute))
      return {};
   const auto type = stage == ShaderStage::Compute ? Stage::Compute : Stage::Pixel;
   const bool literals = options.version >= 408 && options.version <= 507;
   if (literals && (!(HasTriple(code, 0x3f73cf3e) || HasTriple(code, 0x3f73cf3d)) || !HasTriple(code, 0x3f870a3d)))
      return {};
   const auto layout = options.GetLayout();
   bool modified = false;
   auto p = DeterminePermutationFromBytecode(options.version, type, code.data(), code.size(), layout != Layout::Custom, &modified, layout);
   return {literals || modified || p.has_value(), p};
}

void Track(State& state, const Options& options, uint32_t hash, Match match)
{
   if (!match.builder)
      return;
   if (match.permutation)
      match.program = RegisterProgram(options, *match.permutation);
   bool inserted = false;
   bool warn_non_stock = false;
   {
      std::scoped_lock lock(state.mutex);
      inserted = state.builders.emplace(hash, match).second;
      if (!match.permutation && !state.warned)
      {
         state.warned = true;
         warn_non_stock = true;
      }
   }
   if (inserted)
   {
      g_tracked_builders.fetch_add(1, std::memory_order_relaxed);
      if (match.permutation)
      {
         if (!g_logged_direct_builder.exchange(true, std::memory_order_relaxed))
            Log::Info("UE::CombineLUT: tracked stock LUT builder 0x{:08X} ({}, {}x)",
               hash, match.permutation->dimensions == Dimensions::Unwrapped2D ? "2D" : "3D", GetLUTSize(options.upgrades));
      }
      else
         g_non_stock_builders.fetch_add(1, std::memory_order_relaxed);
   }
   if (warn_non_stock)
   {
      Log::Warning("UE::CombineLUT: non-stock LUT layout at 0x{:08X}, using the legacy HDR conversion", hash);
      Notifications::Post(Notifications::Kind::Warning, "Custom Unreal LUT layout detected. Using legacy HDR.");
   }
}

Game::DrawResult CaptureDraw(State& state, const Options& options, const Call& call)
{
   std::scoped_lock lock(state.mutex);
   auto it = state.builders.find(call.hashes[size_t(call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel)]);
   if (it == state.builders.end())
      return Game::DrawResult::None;
   const auto& p = it->second.permutation;
   if (IsGradingOnlyLegacyVersion(options.version))
      return p ? ReplacePixelShader(call, it->second.program) : Game::DrawResult::None;
   ComPtr<ID3D11Resource> source;
   if (call.dispatch)
   {
      ComPtr<ID3D11UnorderedAccessView> output;
      call.context->CSGetUnorderedAccessViews(0, 1, &output);
      if (output)
         output->GetResource(&source);
   }
   else
   {
      ComPtr<ID3D11RenderTargetView> output;
      call.context->OMGetRenderTargets(1, &output, nullptr);
      if (output)
         output->GetResource(&source);
   }
   UINT n = 0;
   bool flat = false;
   if (!source || !Describe(source.Get(), flat, n))
      return Game::DrawResult::None;
   auto found = std::ranges::find_if(state.captures, [&](const auto& c) { return c->source == source; });
   if (found == state.captures.end())
   {
      if (state.captures.size() >= 8)
         state.captures.erase(state.captures.begin());
      found = state.captures.insert(state.captures.end(), std::make_shared<Capture>());
   }
   auto& capture = **found;
   capture.source = source;
   capture.flat = flat;
   capture.size = IsShaderLUTSizeVariable(options.version) ? n : GetLUTSize(options.upgrades);
   capture.program = p && flat == (p->dimensions == Dimensions::Unwrapped2D) && Snapshot(call, capture) ? it->second.program : 0;
   capture.pending_rebuild = true;
   // Keep the game's LUT valid for other readers, pending compilation and legacy conversion.
   return Game::DrawResult::None;
}

bool Bind(State& state, const Options& options, const Call& call)
{
   std::scoped_lock lock(state.mutex);
   auto* context = call.context;
   for (UINT slot = 0; slot < 16; ++slot)
   {
      ComPtr<ID3D11ShaderResourceView> input;
      if (call.dispatch)
         context->CSGetShaderResources(slot, 1, &input);
      else
         context->PSGetShaderResources(slot, 1, &input);
      if (!input)
         continue;
      ComPtr<ID3D11Resource> resource;
      input->GetResource(&resource);
      const auto found = std::ranges::find_if(state.captures, [&](const auto& c) { return c->source == resource; });
      if (found == state.captures.end())
         continue;
      auto& capture = **found;
      if (!capture.output && !Allocate(call.device, capture))
         return false;
      const uint64_t generation = g_rebuild_generation.load(std::memory_order_acquire);
      if (generation != state.seen_rebuild_generation)
      {
         state.seen_rebuild_generation = generation;
         state.pending_rebuild = true;
      }
      const bool force_legacy = Display::DisplayMode::IsHdr() && (options.use_legacy_hdr || g_use_legacy_hdr.load(std::memory_order_relaxed));
      const bool want_direct = !force_legacy && capture.program != 0;
      const uint8_t target_mode = want_direct ? 1 : 2;
      const bool needs_rebuild = !want_direct || capture.pending_rebuild || state.pending_rebuild || capture.built_mode != target_mode;
      bool direct = want_direct;
      if (needs_rebuild)
      {
         Draw::D3D11::StateStack saved{.mask = Draw::COMPUTE};
         Draw::D3D11::Save(context, saved);
         direct = want_direct && BindShader(call, capture.program, ShaderStage::Compute);
         if (direct)
         {
            for (UINT i = 0; i < capture.buffers.size(); ++i)
               context->CSSetConstantBuffers(i, 1, capture.buffers[i].GetAddressOf());
            for (UINT i = 0; i < capture.textures.size(); ++i)
            {
               context->CSSetShaderResources(i, 1, capture.textures[i].GetAddressOf());
               context->CSSetSamplers(i, 1, capture.samplers[i].GetAddressOf());
            }
         }
         else
         {
            if (!options.fallback[capture.flat] || !BindShader(call, options.fallback[capture.flat], ShaderStage::Compute))
            {
               Draw::D3D11::Restore(context, saved);
               return false;
            }
            D3D11_SAMPLER_DESC desc{D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, 0, 1, D3D11_COMPARISON_NEVER, {}, 0, D3D11_FLOAT32_MAX};
            ComPtr<ID3D11SamplerState> sampler;
            if (FAILED(call.device->CreateSamplerState(&desc, &sampler)))
            {
               Draw::D3D11::Restore(context, saved);
               return false;
            }
            context->CSSetShaderResources(0, 1, input.GetAddressOf());
            context->CSSetSamplers(0, 1, sampler.GetAddressOf());
         }
         context->CSSetUnorderedAccessViews(0, 1, capture.output.GetAddressOf(), nullptr);
         const UINT group = direct ? 4 : 8;
         const UINT groups = (capture.size + group - 1) / group;
         context->Dispatch(capture.flat ? (capture.size * capture.size + group - 1) / group : groups, groups, capture.flat ? 1 : groups);
         Draw::D3D11::Restore(context, saved);
         capture.pending_rebuild = false;
         capture.built_mode = direct ? 1 : 2;
         state.pending_rebuild = false;
         ++state.rebuild_count;
         g_rebuild_count.fetch_add(1, std::memory_order_relaxed);
      }
      if (call.dispatch)
         context->CSSetShaderResources(slot, 1, capture.view.GetAddressOf());
      else
         context->PSSetShaderResources(slot, 1, capture.view.GetAddressOf());
      const uint8_t mode = direct ? 1 : 2;
      if (g_last_mode.exchange(mode, std::memory_order_relaxed) != mode)
         Log::Info("UE::CombineLUT: active mode -> {} (size={}, {})", direct ? "Direct" : "LegacyFallback", capture.size, capture.flat ? "2D" : "3D");
      return true;
   }
   return false;
}

void OnPresent(const Options& options, bool enabled)
{
   if (!options.enabled || options.version < 408)
      return;
   if (HasUpgrade(options.upgrades, Upgrades::ImprovePrecision))
   {
      const int32_t target = enabled ? int32_t(GetLUTSize(options.upgrades)) : int32_t(OriginalLUTSize);
      const auto current = Console::Get<int32_t>(L"r.LUT.Size");
      if (current && *current != target)
         Console::Set(L"r.LUT.Size", target);
   }
   if (enabled && options.version >= 503)
   {
      if (Console::FindVariable(L"r.LUT.UpdateEveryFrame").kind == Console::ValueKind::Bool)
      {
         const auto current = Console::Get<bool>(L"r.LUT.UpdateEveryFrame");
         if (current && !*current)
            Console::Set(L"r.LUT.UpdateEveryFrame", true);
      }
      else
      {
         const auto current = Console::Get<int32_t>(L"r.LUT.UpdateEveryFrame");
         if (current && *current == 0)
            Console::Set(L"r.LUT.UpdateEveryFrame", int32_t(1));
      }
   }
}

void RequestRebuild()
{
   g_rebuild_generation.fetch_add(1, std::memory_order_release);
}

void SetUseLegacyHDR(bool enabled)
{
   if (g_use_legacy_hdr.exchange(enabled, std::memory_order_relaxed) != enabled)
      Log::Info("UE::CombineLUT: UseLegacyHDR -> {}", enabled);
   RequestRebuild();
}

bool IsUsingLegacyHDR()
{
   return g_use_legacy_hdr.load(std::memory_order_relaxed);
}

std::string GetStatus()
{
   const uint32_t builders = g_tracked_builders.load(std::memory_order_relaxed);
   const uint32_t non_stock = g_non_stock_builders.load(std::memory_order_relaxed);
   const uint64_t rebuilds = g_rebuild_count.load(std::memory_order_relaxed);
   const uint8_t mode = g_last_mode.load(std::memory_order_relaxed);
   if (mode == 3)
      return "Disabled";
   const char* mode_name = mode == 1 ? "Direct" : (mode == 2 ? "Legacy" : (g_initialized.load(std::memory_order_relaxed) ? "Ready" : "Waiting"));
   return std::format("{} (builders={}, non_stock={}, rebuilds={})", mode_name, builders, non_stock, rebuilds);
}
} // namespace CombineLUT
} // namespace UE
} // namespace Engine
} // namespace Luma
