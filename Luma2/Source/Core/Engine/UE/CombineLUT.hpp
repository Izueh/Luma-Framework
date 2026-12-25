#pragma once

#include "Game/Game.hpp"
#include "Utils/Hash.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {

// Layouts are independent of a mod's serialized game IDs.
enum class Layout
{
   Stock,
   Oak,
   Grounded,
   Shadows,
   GetEven,
   Bulletstorm,
   Custom
};

using ShaderDefines = std::vector<std::pair<std::string, std::string>>;

uint64_t RegisterShader(uint32_t key, std::string_view file, std::string_view entry, bool compute, ShaderDefines defines, std::string_view game_define);
bool BindShader(const Game::D3D11::Call& call, uint64_t hash, ShaderStage stage);
Game::DrawResult ReplacePixelShader(const Game::D3D11::Call& call, uint64_t hash);

namespace CombineLUT {

enum class Stage : uint8_t
{
   Pixel,
   Compute
};

enum class Dimensions : uint8_t
{
   Unwrapped2D,
   Volume3D
};

enum class Method : uint8_t
{
   Filmic,
   ACESInnerLUT
};

enum class CallType : uint8_t
{
   Original,
   Luma,
   LumaForceCompute
};

// Combined LUT upgrades. Each one changes both the LUT builders (Luma's ones through shader defines, the game's ones through patches) and the tonemappers that sample the LUTs (through patches),
// in pairs, so they are decided on boot and can't change after.
enum class Upgrades : uint32_t
{
   None = 0,
   FixEarlyLog = 1 << 0, // UE 4.8-4.15: add the (4.16) black offset to the LUT input log encoding, it clipped near black detail
   ImprovePrecision = 1 << 1, // UE 4.8+: bigger LUTs than the default 32x, through patches up to 5.1 and through "r.LUT.Size" after.
   FixOutputScale = 1 << 2, // UE 4.8-5.7: drop the 1/1.05 LUT output scale (and the tonemappers 1.05 multiplication), it wasted part of the LUT range
   ExtendLogRange = 1 << 3, // UE 4.8-5.7: encode more stops in the LUT input log encoding than the hard-coded 14 (which clipped highlights at ~44 linear), see "GetLogRange()"
   All = FixEarlyLog | ImprovePrecision | FixOutputScale | ExtendLogRange,
};

inline constexpr std::string_view COMBINED_LUT_NAME = "ue_combined_lut";
inline constexpr uint64_t COMBINED_LUT = Utils::Hash::Name(COMBINED_LUT_NAME);
inline constexpr Dimensions DefaultDimensions = Dimensions::Volume3D; // Always true in SM5 DX11/DX12
inline constexpr uint32_t OriginalLUTSize = 32;
inline constexpr uint32_t ImprovedLUTSize = 48;
inline constexpr float OriginalLogRange = 14.f;
inline constexpr float ExtendedLogRange = 18.f; // ~210 linear at the top (with the improved LUT size: 0.38 stops per texel, vanilla was 0.45)
inline constexpr float ExtendedLogRangeOriginalLUTSize = 16.f; // ~96 linear at the top (0.52 stops per texel)
inline constexpr uint8_t MaxGradingLUTCount = 4; // Unreal Engine supports up to 4 LUTs, but the boot set only uses 1.

struct Permutation
{
   uint16_t version = 0; // UE 4.27 = 427, UE 5.9 = 509.
   uint8_t grading_luts = 0;
   Dimensions dimensions = Dimensions::Volume3D;
   Stage stage = Stage::Pixel;
   Method method = Method::Filmic;
   bool output_srgb = false; // Since UE 5.x
   // Extra UE4 $Globals registers declared before the stock parameters, shifting the whole cbuffer layout.
   // 1 for UE 4.11-4.21 projects with "vr.InstancedStereo" (its "bIsInstancedStereo" global), more for engines that added globals to common includes.
   // These come from headers included before the tonemapping ones, so they aren't meant for the LUT, and we assume it never reads them (they are only padding to us).
   // If one was read, the detected offset would be wrong and the stock layout check would reject the shader, falling back to Legacy HDR.
   uint8_t leading_registers = 0;

   // Luma specific
   CallType call_type = CallType::Original;
   bool luma_edits = true; // Controls ENABLE_LUMA in the shader.
   bool skip_temperature = false; // Stock UE 4.27 can omit neutral white balance.

   static constexpr uint8_t parameters_number = 9;
   static constexpr uint8_t max_leading_registers = 15;

   static constexpr bool CanHaveInstancedStereo(uint16_t version)
   {
      return version >= 411 && version <= 421;
   }

   static constexpr bool CanHaveLeadingRegisters(uint16_t version)
   {
      return version >= 400 && version <= 427;
   }

   constexpr bool IsValid() const
   {
      if (version != 300 && !(version >= 400 && version <= 427) && !(version >= 500 && version <= 509))
         return false;
      if (grading_luts > MaxGradingLUTCount)
         return false;
      if (stage != Stage::Pixel && stage != Stage::Compute)
         return false;
      if (call_type > CallType::LumaForceCompute)
         return false;
      if (call_type == CallType::LumaForceCompute && stage != Stage::Compute)
         return false;
      if (method != Method::Filmic && method != Method::ACESInnerLUT)
         return false;
      if (method == Method::ACESInnerLUT && version < 508)
         return false;
      if (skip_temperature && version != 427)
         return false;
      // The LUT mixer is only replaced in place of the original draw (it's a pixel shader writing to a 16^3 SDR texture)
      if (version != 0 && version <= 407 && (stage != Stage::Pixel || call_type != CallType::Original))
         return false;
      if (leading_registers > max_leading_registers || (leading_registers != 0 && !CanHaveLeadingRegisters(version)))
         return false;
      return true;
   }

   constexpr uint32_t Key() const
   {
      // Bit 0 is the ACES method in UE 5.8+ and the skip-temperature permutation in UE 4.27.
      // Bits 4-5: call type; bit 6: baseline variant; bit 7 and bits 21-23: leading registers (low bit, then the upper three).
      return 0xCE000000u |
         (uint32_t(leading_registers >> 1) << 21) |
         (uint32_t(version) << 12) |
         (uint32_t(grading_luts) << 8) |
         (uint32_t(leading_registers & 1) << 7) |
         (uint32_t(!luma_edits) << 6) |
         (uint32_t(call_type) << 4) |
         (uint32_t(output_srgb) << 3) |
         (uint32_t(dimensions) << 2) |
         (uint32_t(stage) << 1) | uint32_t(method) | uint32_t(skip_temperature);
   }

   // 5.7 changed the volume compute group from 8^3 to 4^3. Keep the game's dispatch counts intact by compiling exactly that group into our shader.
   constexpr uint32_t ThreadGroupSize() const
   {
      return (call_type != CallType::Original || (version >= 507 && dimensions == Dimensions::Volume3D)) ? 4 : 8;
   }

   constexpr const char* EntryPoint() const
   {
      if (version == 300)
         return "main";
      return stage == Stage::Compute ? "mainCS" : "mainPS";
   }

   std::array<std::pair<const char*, std::string>, parameters_number + 1> Defines() const
   {
      return {{
         {"LUMA_UE_VERSION", std::to_string(version)},
         {"LUMA_UE_LUT_COUNT", std::to_string(grading_luts)},
         {"LUMA_UE_LUT_2D", dimensions == Dimensions::Unwrapped2D ? "1" : "0"},
         {"LUMA_UE_COMPUTE", stage == Stage::Compute ? "1" : "0"},
         {"CALL_TYPE", (call_type >= CallType::LumaForceCompute) ? "2" : (call_type != CallType::Original ? "1" : "0")},
         {"TONEMAPPING_METHOD", method == Method::ACESInnerLUT ? "1" : "0"},
         {"THREADGROUP_SIZE", std::to_string(ThreadGroupSize())},
         {"OUTPUT_DEVICE_SRGB", output_srgb ? "1" : "0"},
         {"ENABLE_LUMA", luma_edits ? "1" : "0"},
         {"LUMA_UE_LEADING_REGISTERS", std::to_string(leading_registers)},
      }};
   }
};

struct Options
{
   uint16_t version = 0;
   std::string_view game_define;
   Layout (*layout_override)(uint16_t version) = nullptr;
   Upgrades upgrades = Upgrades::None;
   bool enabled = true;
   bool use_legacy_hdr = false;
   std::array<uint64_t, 2> fallback{};

   Layout GetLayout() const { return layout_override ? layout_override(version) : Layout::Stock; }
};

struct Match
{
   bool builder = false;
   std::optional<Permutation> permutation;
   uint64_t program = 0;
};

struct Capture;
struct CaptureD3D12;

struct State
{
   std::mutex mutex;
   std::unordered_map<uint32_t, Match> builders;
   std::vector<std::shared_ptr<Capture>> captures;
   std::vector<std::shared_ptr<CaptureD3D12>> captures_d3d12;
   bool warned = false;
   bool pending_rebuild = false;
   uint64_t seen_rebuild_generation = 0;
   uint64_t rebuild_count = 0;
};

constexpr Upgrades operator|(Upgrades a, Upgrades b)
{
   return Upgrades(uint32_t(a) | uint32_t(b));
}

constexpr Upgrades operator&(Upgrades a, Upgrades b)
{
   return Upgrades(uint32_t(a) & uint32_t(b));
}

constexpr bool HasUpgrade(Upgrades upgrades, Upgrades upgrade)
{
   return (uint32_t(upgrades) & uint32_t(upgrade)) != 0;
}

// UE 4.8-5.1 hard-coded the combined LUT size to 32 (texels per channel), both in the LUT builders and in the tonemappers that sample it.
// 5.2+ made it variable ("r.LUT.Size", passed to the shaders through their constant buffers), so it's changed through the console variable at runtime instead.
constexpr bool IsShaderLUTSizeVariable(uint32_t version)
{
   return version >= 502;
}

constexpr uint32_t GetLUTSize(Upgrades upgrades)
{
   return HasUpgrade(upgrades, Upgrades::ImprovePrecision) ? ImprovedLUTSize : OriginalLUTSize;
}

constexpr float GetLogRange(Upgrades upgrades)
{
   return HasUpgrade(upgrades, Upgrades::ExtendLogRange) ? (HasUpgrade(upgrades, Upgrades::ImprovePrecision) ? ExtendedLogRange : ExtendedLogRangeOriginalLUTSize) : OriginalLogRange;
}

constexpr bool IsSupportedVersion(uint32_t version)
{
   return version == 300 || (version >= 400 && version <= 427) || (version >= 500 && version <= 509);
}

// Up to 4.7, the combined LUT only mixed SDR grading LUTs (16^3, 8 bit), tonemapping was done per pixel later.
// Its shader, draw and globals didn't change from 4.0 to 4.7.
constexpr bool IsGradingOnlyLegacyVersion(uint32_t version)
{
   return version != 0 && version <= 407;
}

inline std::optional<Permutation> Select(uint32_t major, uint32_t minor, uint8_t lut_count, Dimensions dimensions, Stage stage, Method method = Method::Filmic)
{
   if (major > 5 || minor > 99)
      return std::nullopt;

   Permutation p{uint16_t(major * 100 + minor), lut_count, dimensions, stage, method};
   return p.IsValid() ? std::optional{p} : std::nullopt;
}

// The stock layout and the instanced stereo one are always included. "extra_leading_registers" adds another layout shift,
// which is only known once the game creates its shaders (see "DeterminePermutationFromBytecode()").
template <class Callback>
void ForEachPermutation(uint16_t version, Callback&& callback, Dimensions dimensions = DefaultDimensions, uint8_t extra_leading_registers = 0)
{
   if (!IsSupportedVersion(version) || (version >= 508 && dimensions == Dimensions::Unwrapped2D))
      return;

   if (version == 300)
   {
      for (uint8_t count = 0; count <= MaxGradingLUTCount; ++count)
         callback(Permutation{version, count, Dimensions::Unwrapped2D});
      return;
   }
   std::array<uint8_t, 3> leading_registers_set{0, 0, 0};
   size_t leading_registers_count = 1;
   const auto add_leading_registers = [&](uint8_t leading_registers) {
      if (!Permutation::CanHaveLeadingRegisters(version) || leading_registers > Permutation::max_leading_registers)
         return;
      for (size_t i = 0; i < leading_registers_count; ++i)
         if (leading_registers_set[i] == leading_registers)
            return;
      leading_registers_set[leading_registers_count++] = leading_registers;
   };
   if (Permutation::CanHaveInstancedStereo(version))
      add_leading_registers(1);
   add_leading_registers(extra_leading_registers);

   for (auto stage : {Stage::Pixel, Stage::Compute})
   {
      // Before 4.16 there was no compute shader version, and since 5.8 there is no pixel shader version.
      if ((stage == Stage::Compute && version < 416) || (stage == Stage::Pixel && version >= 508))
         continue;

      for (uint8_t lut_count = 0; lut_count <= MaxGradingLUTCount; ++lut_count)
      {
         if (version >= 500)
         {
            callback(Permutation{version, lut_count, dimensions, stage, Method::Filmic});
            callback(Permutation{version, lut_count, dimensions, stage, Method::Filmic, true});
            continue;
         }
         for (size_t i = 0; i < leading_registers_count; ++i)
         {
            Permutation p{version, lut_count, dimensions, stage, Method::Filmic};
            p.leading_registers = leading_registers_set[i];
            callback(p);
            if (version == 427)
            {
               p.skip_temperature = true;
               callback(p);
            }
         }
      }
   }
}

void Initialize(Options& options);
std::optional<Permutation> DeterminePermutationFromBytecode(uint16_t version, Stage stage, const void* code, size_t size, bool check_stock_layout = true, bool* modified_layout = nullptr, Layout layout = Layout::Stock);
Match Detect(const Options& options, ShaderStage stage, std::span<const uint8_t> code);
void Track(State& state, const Options& options, uint32_t hash, Match match);
Game::DrawResult CaptureDraw(State& state, const Options& options, const Game::D3D11::Call& call);
Game::DrawResult CaptureDraw(State& state, const Options& options, const Game::D3D12::Call& call);
bool Bind(State& state, const Options& options, const Game::D3D11::Call& call);
bool Bind(State& state, const Options& options, const Game::D3D12::Call& call, bool tag_only = false);
void ReleaseDeviceObjects(ID3D12Device* device);
void OnPresent(const Options& options, bool enabled);
void RequestRebuild();
void SetUseLegacyHDR(bool enabled);
bool IsUsingLegacyHDR();
std::string GetStatus();
} // namespace CombineLUT
} // namespace UE
} // namespace Engine
} // namespace Luma
