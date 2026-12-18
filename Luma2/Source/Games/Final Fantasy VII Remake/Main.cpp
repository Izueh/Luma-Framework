#include "Luma.hpp"
#include "Display/DisplayKeys.hpp"
#include "Engine/UE/ConsoleManager.hpp"
#include "Engine/UE/Resolution.hpp"
#include "EngineStalls.hpp"
#include "LevelStreaming.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <vector>

#include <wrl/client.h>

using namespace Luma;

struct Luma::Game::GameDeviceData
{
   struct UpscalingState
   {
      Math::float2 output_resolution = {1.f, 1.f};
      float resolution_scale = 1.f;
   };

   std::atomic<bool> drs_active = false;
   std::atomic<bool> found_per_view_globals = false;
   // The output pass's scene was drawn into "fg_hudless" (LumaData.GameData.HudlessDrawn): its draw adds only the UI
   std::atomic<bool> hudless_drawn = false;
   // Which of "ff7r_light_excess_a" (1) / "_b" (2) holds this frame's light energy above SR's input cap, 0 none
   // (LumaData.GameData.LightExcessDrawn): bloom adds it back
   std::atomic<uint32_t> light_excess_drawn = 0;

   // Render thread only (the TAA draw)
   struct LightExcessHistory
   {
      uint64_t resolved_frame = UINT64_MAX;
      uint64_t generation = 0;
      Math::uint2 size = {};
   } light_excess_history;

   Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_sampler;

   struct SsrHistory
   {
      std::mutex mutex;
      uint64_t velocity_frame = UINT64_MAX;
      const void* velocity_context = nullptr;
      const void* raw_reflection = nullptr;
      uint64_t resolved_frame = UINT64_MAX;
      uint64_t shader_generation = 0;
      Math::uint2 size = {};
      uint32_t logged_fallbacks = 0; // Bits of SsrFallback
   } ssr_history;

   UpscalingState GetUpscaling() const
   {
      const std::shared_lock lock(upscaling_mutex);
      return upscaling;
   }

   void SetUpscaling(Math::float2 output_resolution, float resolution_scale)
   {
      const std::unique_lock lock(upscaling_mutex);
      upscaling = {output_resolution, resolution_scale};
   }

private:
   // Released before calling Core, the graphics API, or the shader writer's caller.
   mutable std::shared_mutex upscaling_mutex;
   UpscalingState upscaling;
};

namespace {
using Game::GameDeviceData;
using Resources::LumaCBuffers::cb_luma_global_settings;

constexpr float PI = 3.14159265358979323846f;
constexpr uint32_t CB_PER_VIEW_GLOBAL_SIZE = 4096;
constexpr uint64_t DECODE_MVS_HASH = "MotionVec_UE4_Decode"_h;
constexpr uint64_t SSR_FILTER_HASH = "FF7R_SSR_Filter"_h;
// D3D11 log-compresses the scene around SR; D3D12 caps it, the energy above the cap going to bloom (Luma_FF7R_SR_HDR.hlsl)
constexpr uint64_t SR_COMPRESS_HASH = "FF7R_SR_Compress"_h;
constexpr uint64_t SR_DECOMPRESS_HASH = "FF7R_SR_Decompress"_h;
constexpr uint64_t SR_CAP_HASH = "FF7R_SR_Cap"_h;
constexpr uint64_t COPY_VS_HASH = "Copy_VS"_h;
// The output pass's target (D3D12), tagged for its size and format
constexpr uint64_t OUTPUT_TARGET = "ff7r_output_target"_h;
constexpr uint64_t SSR_RAW_TARGET = "ff7r_ssr_raw"_h;
constexpr uint64_t SSR_FILTERED_TARGET = "ff7r_ssr_filtered"_h;
constexpr uint64_t SSR_VELOCITY = "ff7r_ssr_velocity"_h;
constexpr std::array SSR_HISTORY_COLOR = {"ff7r_ssr_history_a"_h, "ff7r_ssr_history_b"_h};
constexpr std::array SSR_HISTORY_SURFACE = {"ff7r_ssr_surface_a"_h, "ff7r_ssr_surface_b"_h};
constexpr std::array SSR_FUSED_SHADERS = {"FF7R_SSR_Fused_A"_h, "FF7R_SSR_Fused_B"_h};
#if DEVELOPMENT || TEST
constexpr Settings::Id<bool> SSR_TEMPORAL_ENABLED = {"TemporalSSR"};
#endif
constexpr uint64_t TAA_COLOR_TARGET = "ff7r_taa_color"_h;
// The scene's light energy above SR's input cap, at render resolution (Luma_FF7R_SR_HDR.hlsl): only bloom reads it
// This frame's (aliased) excess, then its accumulation over frames by frame parity (each one reads the other as history)
constexpr uint64_t LIGHT_EXCESS_RAW = "ff7r_light_excess_raw"_h;
constexpr DXGI_FORMAT LIGHT_EXCESS_RAW_FORMAT = DXGI_FORMAT_R11G11B10_FLOAT;
constexpr std::array<uint64_t, 2> LIGHT_EXCESS_HISTORY = {"ff7r_light_excess_a"_h, "ff7r_light_excess_b"_h};
constexpr std::array<uint64_t, 2> LIGHT_EXCESS_RESOLVE_SHADERS = {"FF7R_LightExcess_Resolve_A"_h, "FF7R_LightExcess_Resolve_B"_h};
// A 10% blend per frame needs more than R11G11B10's 6 mantissa bits to converge
constexpr DXGI_FORMAT LIGHT_EXCESS_HISTORY_FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;

std::atomic<bool> can_sharpen_atomic = true;

constexpr std::string_view DESCRIPTION = "Luma for \"Final Fantasy VII Remake\" is developed by Izueh and Pumbo and is open source and free. It adds DLSS and improved HDR "
                                         "tonemapping. Additional thanks to ShortFuse and Musa from the RenoDX team and their HDR mods for Remake and Rebirth, which served "
                                         "as reference. If you enjoy it, consider donating to any of the contributors.";
constexpr std::array<std::string_view, 13> CREDITS = {
   "Main:",
   "Izueh",
   "Pumbo",
   "Acknowledgments:",
   "ShortFuse",
   "Musa",
   "Third Party:",
   "ReShade",
   "ImGui",
   "RenoDX",
   "3Dmigoto",
   "Oklab",
   "DICE (HDR tonemapper)",
};
constexpr std::array<Game::Link, 3> LINKS = {{
   {"Buy Izueh a Coffee on ko-fi", "https://ko-fi.com/izueh"},
   {"Buy Pumbo a Coffee on buymeacoffee", "https://buymeacoffee.com/realfiloppi"},
   {"Buy Pumbo a Coffee on ko-fi", "https://ko-fi.com/realpumbo"},
}};

constexpr std::array<uint32_t, 1> SHADER_HASHES_TAA = {0x4729683B};
constexpr std::array<uint32_t, 1> SHADER_HASHES_TITLE = {0x5FEE74F9};
constexpr std::array<uint32_t, 1> SHADER_HASHES_DOF = {0xB400FAF6};
constexpr std::array<uint32_t, 1> SHADER_HASHES_MOTION_BLUR = {0xB0F56393};
constexpr std::array<uint32_t, 1> SHADER_HASHES_DOWNSAMPLE_BLOOM = {0x2174B927};
constexpr std::array<uint32_t, 1> SHADER_HASHES_BLOOM = {0x4D6F937E};
constexpr std::array<uint32_t, 1> SHADER_HASHES_MENU_SLOWDOWN = {0x968B821F};
constexpr std::array<uint32_t, 1> SHADER_HASHES_TONEMAP = {0xF68D39B5};
constexpr std::array<uint32_t, 1> SHADER_HASHES_VELOCITY_FLATTEN = {0x4EB2EA5B};
constexpr std::array<uint32_t, 1> SHADER_HASHES_VELOCITY_GATHER = {0xFEE03685};
constexpr std::array<uint32_t, 1> SHADER_HASHES_SSAO_TEMPORAL = {0x04BFE575};

// The final output shader (FPostProcessDevicemapPS), all its permutations. One that writes an sRGB or PQ target can draw its scene
// into "fg_hudless" first (FF7R_PostProcess_Scene_<hash>), for FG, and then only add the UI.
struct PostProcessPermutation
{
   uint32_t hash = 0;
   bool is_hdr = false;
   uint64_t scene_shader = 0; // 0 when it can't split
};

constexpr PostProcessPermutation POSTPROCESS_PERMUTATIONS[] = {
#define FF7R_POSTPROCESS_SPLIT(hash, is_hdr) {0x##hash, is_hdr, "FF7R_PostProcess_Scene_" #hash ""_h},
#define FF7R_POSTPROCESS(hash, is_hdr) {0x##hash, is_hdr, 0},
#include "PostProcessPermutations.inl"
#undef FF7R_POSTPROCESS_SPLIT
#undef FF7R_POSTPROCESS
};

constexpr size_t CountPostProcess(bool is_hdr)
{
   size_t count = 0;
   for (const PostProcessPermutation& permutation : POSTPROCESS_PERMUTATIONS)
      count += permutation.is_hdr == is_hdr ? 1 : 0;
   return count;
}

template <bool IsHdr>
constexpr std::array<uint32_t, CountPostProcess(IsHdr)> MakePostProcessHashes()
{
   std::array<uint32_t, CountPostProcess(IsHdr)> hashes = {};
   size_t count = 0;
   for (const PostProcessPermutation& permutation : POSTPROCESS_PERMUTATIONS)
      if (permutation.is_hdr == IsHdr)
         hashes[count++] = permutation.hash;
   return hashes;
}

constexpr std::array<uint32_t, std::size(POSTPROCESS_PERMUTATIONS)> MakeAllPostProcessHashes()
{
   std::array<uint32_t, std::size(POSTPROCESS_PERMUTATIONS)> hashes = {};
   for (size_t i = 0; i < hashes.size(); i++)
      hashes[i] = POSTPROCESS_PERMUTATIONS[i].hash;
   return hashes;
}

constexpr auto SHADER_HASHES_OUTPUT_HDR = MakePostProcessHashes<true>();
constexpr auto SHADER_HASHES_OUTPUT_SDR = MakePostProcessHashes<false>();
constexpr auto SHADER_HASHES_OUTPUT = MakeAllPostProcessHashes();
static_assert(SHADER_HASHES_OUTPUT.size() == 256 && SHADER_HASHES_OUTPUT_HDR.size() + SHADER_HASHES_OUTPUT_SDR.size() == SHADER_HASHES_OUTPUT.size());

// The scene shader of the permutation `hash` (0 if it has none)
uint64_t FindPostProcessSceneShader(uint32_t hash)
{
   for (const PostProcessPermutation& permutation : POSTPROCESS_PERMUTATIONS)
      if (permutation.hash == hash)
         return permutation.scene_shader;
   return 0;
}

constexpr std::array<uint32_t, 1> SHADER_HASHES_DOWNSAMPLE_BLOOM_2 = {0xA77F0B56};
constexpr std::array<uint32_t, 2> SHADER_HASHES_UPSCALE_BLOOM = {0xD9E87012, 0x46727E9A};
constexpr std::array<uint32_t, 2> SHADER_HASHES_BLUR_BLOOM = {0xCCD7FA05, 0x69467442};
constexpr std::array<uint32_t, 1> SHADER_HASHES_AMBIENT_OCCLUSION = {0x1D610CBA};
constexpr std::array<uint32_t, 1> SHADER_HASHES_AMBIENT_OCCLUSION_DENOISE_1 = {0x8BD60486};
constexpr std::array<uint32_t, 1> SHADER_HASHES_AMBIENT_OCCLUSION_DENOISE_2 = {0xE6A8D4FB};
constexpr std::array<uint32_t, 1> SHADER_HASHES_SSR = {0x5BF506F3};
constexpr std::array<uint32_t, 1> SHADER_HASHES_REFLECTION_ENV = {0x4E0DA210};

Math::float2 ToFloat(uint2 size)
{
   return {float(size.x), float(size.y)};
}

// Parses UE4 CBPerViewGlobal (4096 bytes) on both D3D11 (via Map/Unmap) and D3D12 (via ReadBoundCBuffer)
bool ParsePerViewGlobal(DeviceData& device_data, std::span<const std::byte> bytes)
{
   if (bytes.size() < CB_PER_VIEW_GLOBAL_SIZE || !device_data.game || device_data.game->found_per_view_globals)
      return false;
   GameDeviceData& data = *device_data.game;

   const auto* f = reinterpret_cast<const Math::float4*>(bytes.data());
   const bool valid_res = f[126].x > 0.f && f[126].y > 0.f && f[125].x > 0.f && f[125].y > 0.f &&
      f[126].z == 1.f / f[126].x && f[126].w == 1.f / f[126].y && f[125].z == 1.f / f[125].x && f[125].w == 1.f / f[125].y;
   const bool valid_jitter = std::fabs(f[118].x) <= 1.f && std::fabs(f[118].y) <= 1.f && (std::fabs(f[118].x) > 0.f || std::fabs(f[118].y) > 0.f);
   if (!valid_res || !valid_jitter)
      return false;

   const uint2 render_size = f[122].x > 0.f && f[122].y > 0.f
      ? uint2{uint32_t(f[122].x + 0.5f), uint32_t(f[122].y + 0.5f)}
      : device_data.GetResolutions().render;

   // Projection matrix rows at float4[24..27]
   const float m11 = f[25].y;
   const float m22 = f[26].z;
   const float m23 = f[26].w;
   const float m32 = f[27].z;
   const float m33 = f[27].w;
   float near_plane = (std::fabs(m22 - m23) > 1e-6f) ? ((m33 - m32) / (m22 - m23)) / 100.f : 0.1f;
   float vert_fov = (std::fabs(m11) > 1e-3f) ? (std::atan(1.f / m11) * 2.f) : (60.f * (PI / 180.f));
   if (near_plane < 0.01f || near_plane > 100.f)
      near_plane = 0.1f;
   if (vert_fov < (10.f * (PI / 180.f)) || vert_fov > (170.f * (PI / 180.f)))
      vert_fov = 60.f * (PI / 180.f);

   // SceneColor entering TAA is already EyeAdaptation-normalized (one = diffuse white); passing f[128].x
   // without a world-space exposure texture makes NGX over-expose by 1/PreExposure and clamp at FP16 max.
   const Camera camera = {.jitter_pixels = {f[118].x * float(render_size.x) * 0.5f, f[118].y * float(render_size.y) * -0.5f},
      .vert_fov = vert_fov,
      .near_plane = near_plane,
      .far_plane = FLT_MAX,
      .pre_exposure = 0.f,
      .camera_cut = f[140].y != 0.f};
   device_data.SetRenderResolution(render_size, &camera);
   data.found_per_view_globals = true;
   return true;
}

void UpdateLumaInstanceDataCB(CB::LumaInstanceData& data, const GameDeviceData* game_data, const Resolutions& resolutions)
{
   if (!game_data)
      return;
   const GameDeviceData::UpscalingState upscaling = game_data->GetUpscaling();
   const Math::float2 render_resolution = ToFloat(resolutions.render);
   data.GameData.RenderResolution = {render_resolution.x, render_resolution.y, 1.0f / render_resolution.x, 1.0f / render_resolution.y};
   data.GameData.OutputResolution = {upscaling.output_resolution.x, upscaling.output_resolution.y,
      1.0f / upscaling.output_resolution.x, 1.0f / upscaling.output_resolution.y};
   data.GameData.ResolutionScale = {upscaling.resolution_scale, 1.0f / upscaling.resolution_scale};
   data.GameData.HudlessDrawn = game_data->hudless_drawn.load(std::memory_order_relaxed) ? 1u : 0u;
   data.GameData.LightExcessDrawn = game_data->light_excess_drawn.load(std::memory_order_relaxed);
}

#if !DEVELOPMENT
void ApplyPreloadArea(bool enabled)
{
   FF7R::LevelStreaming::SetEnabled(enabled);
   FF7R::LevelStreaming::SetMaxRings(0);
   FF7R::LevelStreaming::SetPaceVisibility(true);
   FF7R::EngineStalls::SetSkipContendedPageTrim(false);
}
#endif

// Settings the game's systems read live, at startup (OnGameSettingChanged has the changes)
void ApplyLiveSettings()
{
#if DEVELOPMENT
   FF7R::LevelStreaming::SetEnabled(Settings::Get<bool>("NeighbourPreload"));
   FF7R::LevelStreaming::SetMaxRings(Settings::Get<Settings::EnumIndex>("PreloadReach").value);
   FF7R::LevelStreaming::SetPaceVisibility(Settings::Get<bool>("PaceLevelVisibility"));
   FF7R::EngineStalls::SetSkipContendedPageTrim(Settings::Get<bool>("SkipContendedPageTrim"));
#else
   ApplyPreloadArea(Settings::Get<bool>("PreloadArea"));
#endif
}

void OnInitSwapchain(DeviceData& device_data, IDXGISwapChain*, bool)
{
   static std::once_flag ue_init_once;
   std::call_once(ue_init_once, [] {
      Engine::UE::ApplyResolutionControls();
      ApplyLiveSettings();
      FF7R::LevelStreaming::Install();
      FF7R::EngineStalls::Install();
   });

   if (!device_data.game)
      return;
   const Math::float2 output_resolution = ToFloat(device_data.GetResolutions().output);
   device_data.game->SetUpscaling(output_resolution, 1.f);
   can_sharpen_atomic.store(true, std::memory_order_relaxed);
   cb_luma_global_settings.GameSettings.can_sharpen = 1.f;
   Resources::LumaCBuffers::MarkSettingsDirty();
}

void OnPresent(DeviceData& device_data, IDXGISwapChain*)
{
   if (GameDeviceData* data = device_data.game)
   {
      data->found_per_view_globals = false;
      data->hudless_drawn = false;
      data->light_excess_drawn = 0;
   }
   static std::mt19937 random_generator(uint32_t(std::chrono::system_clock::now().time_since_epoch().count()));
   static auto random_range = static_cast<float>((std::mt19937::max)() - (std::mt19937::min)());
   cb_luma_global_settings.GameSettings.custom_random = static_cast<float>(random_generator() + (std::mt19937::min)()) / random_range;
}

// Whether this is the frame's output pass. Every output draw starts without the hudless split (its callback may add it).
bool BeginOutputPass(DeviceData* device_data, bool is_hdr)
{
   if (!device_data)
      return false;
   if (device_data->game)
      device_data->game->hudless_drawn = false;
   if (device_data->HasPass(PassMarker::MainPostProcessing) || !device_data->HasPass(PassMarker::Taa))
      return false;
   Resources::Scaling::End(device_data->device);
   device_data->MarkPass(PassMarker::Upscaling);
   device_data->MarkPass(PassMarker::MainPostProcessing);
   Display::DisplayMode::SetGameHdr(is_hdr);
   return true;
}

// The scene shader the output pass draws into "fg_hudless" first, for FG. 0 if it doesn't split.
template <size_t N>
uint64_t GetHudlessSceneShader(const std::array<uint32_t, N>& hashes)
{
   if (!Effects::FG::ShouldGenerate())
      return 0;
   return FindPostProcessSceneShader(hashes[size_t(ShaderStage::Pixel)]);
}

void SyncTemporalAASamples(uint2 render_size, uint2 upscaled_size, bool sr_active)
{
   if (!Engine::UE::Console::GetManager())
      return;

   static std::mutex taa_samples_mutex;
   static std::optional<int32_t> original_taa_samples;
   static std::optional<int32_t> applied_taa_samples;

   std::scoped_lock lock(taa_samples_mutex);
   if (!sr_active)
   {
      if (applied_taa_samples && original_taa_samples)
      {
         Engine::UE::Console::Set(L"r.TemporalAASamples", *original_taa_samples);
         applied_taa_samples.reset();
         original_taa_samples.reset();
      }
      return;
   }

   if (render_size.y == 0)
      return;
   const float ratio = std::max(float(upscaled_size.y) / float(render_size.y), 1.f);
   const float raw = std::clamp(8.f * ratio * ratio, 8.f, 64.f);
   const int32_t target_samples = 1 << int(std::lround(std::log2(raw)));
   if (applied_taa_samples == target_samples)
      return;

   if (!original_taa_samples)
      original_taa_samples = Engine::UE::Console::Get<int32_t>(L"r.TemporalAASamples");
   if (Engine::UE::Console::Set(L"r.TemporalAASamples", target_samples))
      applied_taa_samples = target_samples;
}

Effects::SR::DrawOverrides PrepareTaaSr(DeviceData& device_data, uint2 render_size, uint2 upscaled_size)
{
   Resources::Scaling::SetTargetResolution(device_data.device, upscaled_size);
   SyncTemporalAASamples(render_size, upscaled_size, Effects::SR::IsActive());
   Effects::SR::DrawOverrides overrides;
   overrides.output_size = upscaled_size;
   overrides.render_size = render_size;

   if (GameDeviceData* data = device_data.game)
   {
      const Math::float2 upscaled_resolution = ToFloat(upscaled_size);
      const float resolution_scale = float(render_size.x) / float(upscaled_size.x);
      data->SetUpscaling(upscaled_resolution, resolution_scale);

      float sr_scale = 1.f;
      if (!data->drs_active && resolution_scale == 1.f)
         sr_scale = 1.f;
      else if (resolution_scale < 0.5f - FLT_EPSILON)
      {
         sr_scale = resolution_scale;
         data->drs_active = true;
      }
      else
      {
         sr_scale = 1.f / 1.5f;
         data->drs_active = true;
      }
      const double aspect = double(upscaled_size.x) / double(upscaled_size.y);
      overrides.settings_render_size = Math::FindClosestIntegerResolutionForAspectRatio(
         double(upscaled_size.x) * sr_scale, double(upscaled_size.y) * sr_scale, aspect);
      overrides.dynamic_resolution = data->drs_active;

      const Math::float2 output_resolution = ToFloat(device_data.GetResolutions().output);
      const bool sharpen_ok = output_resolution == upscaled_resolution;
      can_sharpen_atomic.store(sharpen_ok, std::memory_order_relaxed);
      const float can_sharpen = sharpen_ok ? 1.f : 0.f;
      if (cb_luma_global_settings.GameSettings.can_sharpen != can_sharpen)
      {
         cb_luma_global_settings.GameSettings.can_sharpen = can_sharpen;
         Resources::LumaCBuffers::MarkSettingsDirty();
      }
   }
   device_data.SetRenderResolution(render_size, nullptr, overrides.dynamic_resolution.value_or(false));
   return overrides;
}

template <typename Device>
bool HasSsrHistory(const GameDeviceData::SsrHistory& history, Device* device, uint64_t frame, uint64_t generation, uint2 size)
{
   const size_t previous = (frame & 1u) ^ 1u;
   return frame > 0 && history.resolved_frame == frame - 1 && history.shader_generation == generation &&
      history.size.x == size.x && history.size.y == size.y && Resources::Database::FindTexture(device, SSR_HISTORY_COLOR[previous]) &&
      Resources::Database::FindTexture(device, SSR_HISTORY_SURFACE[previous]);
}

// Why the temporal SSR fell back to the spatial filter for a frame. Logged the first time each happens: a trace shows how often
// (FF7R_SSR_Filter runs in place of FF7R_SSR_Fused_*).
enum class SsrFallback : uint8_t
{
   NoSsrDraw,
   OtherCommandList,
   OtherSsrTarget,
   NoVelocity,
   VelocityFormat,
   NoShaderStore,
   HistoryTextures,
   DrawFailed,
};

std::string_view GetName(SsrFallback reason)
{
   switch (reason)
   {
   case SsrFallback::NoSsrDraw: return "the SSR draw wasn't seen this frame";
   case SsrFallback::OtherCommandList: return "SSR and the reflection composition are on different command lists";
   case SsrFallback::OtherSsrTarget: return "the reflection composition reads another SSR target";
   case SsrFallback::NoVelocity: return "no SSR velocity texture";
   case SsrFallback::VelocityFormat: return "the SSR velocity texture's format or size changed";
   case SsrFallback::NoShaderStore: return "no shader store";
   case SsrFallback::HistoryTextures: return "the history textures couldn't be created";
   default: return "the temporal pass couldn't be drawn";
   }
}

void LogSsrFallback(GameDeviceData::SsrHistory& history, SsrFallback reason, uint64_t frame)
{
   const uint32_t bit = 1u << uint32_t(reason);
   if (history.logged_fallbacks & bit)
      return;
   history.logged_fallbacks |= bit;
   Luma::Log::Info("[FF7R SSR] Temporal SSR fell back to the spatial filter at frame {}: {}", frame, GetName(reason));
}

void RecordSsrHistory(GameDeviceData::SsrHistory& history, uint64_t frame, uint64_t generation, uint2 size)
{
   history.resolved_frame = frame;
   history.shader_generation = generation;
   history.size = size;
}

Resources::Database::CustomData SsrResolveData(bool history_valid, uint2 size)
{
   return {.custom_data_1 = uint32_t(history_valid), .custom_data_2 = size.x | (size.y << 16)};
}

// Always on in published builds; Development and Test builds can turn it off to compare
bool IsTemporalSsrEnabled()
{
#if DEVELOPMENT || TEST
   return Settings::Get(SSR_TEMPORAL_ENABLED);
#else
   return true;
#endif
}

namespace D3D11Events {
struct MappedPerViewGlobal
{
   ID3D11Resource* resource = nullptr;
   const std::byte* data = nullptr;
};

thread_local MappedPerViewGlobal mapped_per_view_global;

bool IsPerViewGlobalBuffer(ID3D11Resource* resource)
{
   Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
   if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(&buffer))))
      return false;
   D3D11_BUFFER_DESC desc = {};
   buffer->GetDesc(&desc);
   return (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0 && desc.ByteWidth == CB_PER_VIEW_GLOBAL_SIZE;
}

void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   if (!mapped.pData || (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD && type != D3D11_MAP_READ_WRITE))
      return;
   Microsoft::WRL::ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   DeviceData* device_data = device ? Devices::Find(device.Get()) : nullptr;
   if (!device_data || !device_data->game || device_data->game->found_per_view_globals)
      return;
   if (IsPerViewGlobalBuffer(resource))
      mapped_per_view_global = {resource, static_cast<const std::byte*>(mapped.pData)};
}

bool OnUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT)
{
   if (mapped_per_view_global.resource != resource || !mapped_per_view_global.data)
      return false;
   const std::byte* data = mapped_per_view_global.data;
   mapped_per_view_global = {};
   Microsoft::WRL::ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (DeviceData* device_data = device ? Devices::Find(device.Get()) : nullptr)
      ParsePerViewGlobal(*device_data, std::span(data, CB_PER_VIEW_GLOBAL_SIZE));
   return false;
}

bool OnUpdateSubresource(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT, const D3D11_BOX*, const void* data, UINT, UINT, UINT)
{
   if (!data)
      return false;
   Microsoft::WRL::ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   DeviceData* device_data = device ? Devices::Find(device.Get()) : nullptr;
   if (!device_data || !device_data->game || device_data->game->found_per_view_globals)
      return false;
   if (IsPerViewGlobalBuffer(resource))
      ParsePerViewGlobal(*device_data, std::span(static_cast<const std::byte*>(data), CB_PER_VIEW_GLOBAL_SIZE));
   return false;
}

Game::DrawResult OnDrawSsr(const Game::D3D11::Call& call)
{
   if (!IsTemporalSsrEnabled() || !call.device_data || !call.device_data->game)
      return Game::DrawResult::None;
   auto& history = call.device_data->game->ssr_history;
   const std::scoped_lock lock(history.mutex);
   ID3D11Resource* const velocity = Resources::Database::TagBoundSRV(call.context, ShaderStage::Pixel, 6, SSR_VELOCITY);
   history.raw_reflection = velocity ? Resources::Database::TagBoundRTV(call.context, 0, SSR_RAW_TARGET) : nullptr;
   history.velocity_frame = history.raw_reflection ? call.device_data->GetFrameInfo().timing.frame_index : UINT64_MAX;
   history.velocity_context = call.context;
   return Game::DrawResult::None;
}

Game::DrawResult OnDrawReflectionEnv(const Game::D3D11::Call& call)
{
   if (!call.device || !call.context || !call.device_data || !call.device_data->game || !Resources::Database::HasShader(call.device, COPY_VS_HASH))
      return Game::DrawResult::None;
   ID3D11Resource* const ssr_res = Resources::Database::TagBoundSRV(call.context, ShaderStage::Pixel, 11, SSR_RAW_TARGET);
   if (!ssr_res)
      return Game::DrawResult::None;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> ssr_tex;
   if (FAILED(ssr_res->QueryInterface(IID_PPV_ARGS(&ssr_tex))))
      return Game::DrawResult::None;
   D3D11_TEXTURE2D_DESC ssr_desc = {};
   ssr_tex->GetDesc(&ssr_desc);
   if (ssr_desc.SampleDesc.Count != 1)
      return Game::DrawResult::None;
   Draw::D3D11::StateStack state;
   state.mask = {.shaders = Draw::VERTEX_AND_PIXEL, .targets = true, .blend = true, .viewports = true, .input_assembler = true};
   Draw::D3D11::Save(call.context, state);

   const D3D11_VIEWPORT& prev_vp = state.viewports[0];
   const uint2 render_size = state.viewport_count > 0 && prev_vp.Width > 0.f && prev_vp.Height > 0.f
      ? uint2{std::min(uint32_t(prev_vp.Width + 0.5f), ssr_desc.Width), std::min(uint32_t(prev_vp.Height + 0.5f), ssr_desc.Height)}
      : uint2{ssr_desc.Width, ssr_desc.Height};

   auto& history = call.device_data->game->ssr_history;
   std::unique_lock lock(history.mutex, std::defer_lock);
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   const size_t index = frame & 1u;
   uint64_t shader = SSR_FILTER_HASH;
   uint64_t color = SSR_FILTERED_TARGET;
   uint2 output_size = {ssr_desc.Width, ssr_desc.Height};
   uint64_t generation = 0;
   Resources::Database::CustomData custom;
   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> guide;
   constexpr UINT BIND = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   if (IsTemporalSsrEnabled() && state.viewport_count > 0 && prev_vp.TopLeftX == 0.f && prev_vp.TopLeftY == 0.f &&
      ssr_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && render_size.x <= 0xffffu && render_size.y <= 0xffffu &&
      Resources::Database::HasShader(call.device, SSR_FUSED_SHADERS[index]))
   {
      lock.lock();
      if (history.velocity_frame == frame && history.velocity_context == call.context && history.raw_reflection == ssr_res && history.resolved_frame != frame)
      {
         Microsoft::WRL::ComPtr<ID3D11Texture2D> velocity;
         ID3D11Resource* const velocity_res = Resources::Database::FindResource(call.device, SSR_VELOCITY).resource;
         const auto revision = Resources::Database::GetGeneration(call.device);
         if (revision && velocity_res && SUCCEEDED(velocity_res->QueryInterface(IID_PPV_ARGS(&velocity))))
         {
            D3D11_TEXTURE2D_DESC desc;
            velocity->GetDesc(&desc);
            const bool fits = desc.Format == DXGI_FORMAT_R16G16_UNORM && desc.Width >= render_size.x && desc.Height >= render_size.y &&
               desc.SampleDesc.Count == 1 && desc.ArraySize == 1;
            const std::optional<Resources::Database::D3D11::Texture> surface =
               fits ? Resources::Database::GetTexture(call.device, SSR_HISTORY_SURFACE[index], render_size.x, render_size.y, ssr_desc.Format, BIND) : std::nullopt;
            if (surface && Resources::Database::GetTexture(call.device, SSR_HISTORY_COLOR[index], render_size.x, render_size.y, ssr_desc.Format, BIND))
            {
               guide = surface->rtv;
               if (guide)
               {
                  generation = *revision;
                  custom = SsrResolveData(HasSsrHistory(history, call.device, frame, generation, render_size), render_size);
                  shader = SSR_FUSED_SHADERS[index];
                  color = SSR_HISTORY_COLOR[index];
                  output_size = render_size;
               }
            }
         }
      }
      if (!guide)
         lock.unlock();
   }
   if (!Resources::Database::HasShader(call.device, shader))
      return Game::DrawResult::None;
   const std::optional<Resources::Database::D3D11::Texture> filtered = Resources::Database::GetTexture(call.device, color, output_size.x, output_size.y, ssr_desc.Format, BIND);
   ID3D11Texture2D* const filtered_tex = filtered ? filtered->resource.Get() : nullptr;
   ID3D11RenderTargetView* const filtered_rtv = filtered ? filtered->rtv.Get() : nullptr;
   if (!filtered_rtv)
      return Game::DrawResult::None;

   const D3D11_VIEWPORT vp = {0.f, 0.f, float(render_size.x), float(render_size.y), 0.f, 1.f};
   call.context->RSSetViewports(1, &vp);
   ID3D11RenderTargetView* const targets[] = {filtered_rtv, guide.Get()};
   call.context->OMSetRenderTargets(guide ? 2 : 1, targets, nullptr);
   call.context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
   call.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   Resources::Database::BindShader(call.context, COPY_VS_HASH);
   Resources::Database::BindShader(call.context, shader, custom);
   call.context->Draw(4, 0);
   Trace::Capture::RecordLumaPass(call.context, guide ? "Luma_FF7R_SSR_Fused" : "Luma_FF7R_SSR_Filter", shader);

   Draw::D3D11::Restore(call.context, state);

   const D3D11_BOX copy_box = {0, 0, 0, render_size.x, render_size.y, 1};
   call.context->CopySubresourceRegion(ssr_tex.Get(), 0, 0, 0, 0, filtered_tex, 0, &copy_box);
   if (guide && Resources::Database::GetGeneration(call.device) == generation)
      RecordSsrHistory(history, frame, generation, render_size);
   return Game::DrawResult::None;
}

Game::DrawResult OnDrawTaa(const Game::D3D11::Call& call)
{
   if (!call.device || !call.device_data || call.device_data->HasPass(PassMarker::MainPostProcessing))
      return Game::DrawResult::None;
   call.device_data->MarkPass(PassMarker::Taa);

   ID3D11Resource* const output_res = Resources::Database::TagBoundRTV(call.context, 0, OUTPUT_TARGET);
   ID3D11Resource* const depth_res = Resources::Database::TagBoundSRV(call.context, ShaderStage::Pixel, 1, Resources::Database::Scene::DEPTH);
   ID3D11Resource* const color_res = Resources::Database::TagBoundSRV(call.context, ShaderStage::Pixel, 2, TAA_COLOR_TARGET);
   if (!output_res || !depth_res || !color_res)
      return Game::DrawResult::None;

   Microsoft::WRL::ComPtr<ID3D11Texture2D> output_tex;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> color_tex;
   if (FAILED(output_res->QueryInterface(IID_PPV_ARGS(&output_tex))) || FAILED(color_res->QueryInterface(IID_PPV_ARGS(&color_tex))))
      return Game::DrawResult::None;
   D3D11_TEXTURE2D_DESC out_desc = {};
   output_tex->GetDesc(&out_desc);
   D3D11_TEXTURE2D_DESC color_desc = {};
   color_tex->GetDesc(&color_desc);
   const uint2 upscaled_size = {out_desc.Width, out_desc.Height};

   UINT viewport_count = 1;
   D3D11_VIEWPORT viewport = {};
   call.context->RSGetViewports(&viewport_count, &viewport);
   const uint2 render_size = viewport_count > 0 && viewport.Width > 0.f && viewport.Height > 0.f
      ? uint2{uint32_t(viewport.Width + 0.5f), uint32_t(viewport.Height + 0.5f)}
      : upscaled_size;
   const Effects::SR::DrawOverrides overrides = PrepareTaaSr(*call.device_data, render_size, upscaled_size);
   const bool sr_active = Effects::SR::IsActive();
   if ((!sr_active && !Effects::FG::ShouldGenerate()) || !Resources::Database::HasShader(call.device, DECODE_MVS_HASH) ||
      !Resources::Database::HasShader(call.device, COPY_VS_HASH))
      return Game::DrawResult::None;

   // Decode UE4 motion vectors into the managed Scene::MOTION_VECTORS texture (SR and FG read it)
   const std::optional<Resources::Database::D3D11::Texture> motion_vectors = Resources::Database::GetTexture(call.device, Resources::Database::Scene::MOTION_VECTORS,
      upscaled_size.x, upscaled_size.y, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
   ID3D11RenderTargetView* const mv_rtv = motion_vectors ? motion_vectors->rtv.Get() : nullptr;
   if (!mv_rtv)
      return Game::DrawResult::None;

   bool compressed = sr_active && out_desc.SampleDesc.Count == 1 && color_desc.SampleDesc.Count == 1 &&
      Resources::Database::HasShader(call.device, SR_COMPRESS_HASH) && Resources::Database::HasShader(call.device, SR_DECOMPRESS_HASH);
   const std::optional<Resources::Database::D3D11::Texture> compressed_color = compressed
      ? Resources::Database::GetTexture(call.device, Resources::Database::Sr::COLOR, color_desc.Width, color_desc.Height, color_desc.Format,
           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)
      : std::nullopt;
   const std::optional<Resources::Database::D3D11::Texture> sr_output = compressed_color
      ? Resources::Database::GetTexture(call.device, Resources::Database::Sr::OUTPUT, upscaled_size.x, upscaled_size.y, out_desc.Format,
           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)
      : std::nullopt;
   ID3D11RenderTargetView* const compressed_rtv = compressed_color ? compressed_color->rtv.Get() : nullptr;
   ID3D11ShaderResourceView* const sr_out_srv = sr_output ? sr_output->srv.Get() : nullptr;
   if (!compressed_rtv || !sr_out_srv)
      compressed = false;
   if (!compressed)
   {
      Resources::Database::TagBoundRTV(call.context, 0, Resources::Database::Sr::OUTPUT);
      Resources::Database::TagBoundSRV(call.context, ShaderStage::Pixel, 2, Resources::Database::Sr::COLOR);
   }

   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> prev_rtv;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prev_dsv;
   Microsoft::WRL::ComPtr<ID3D11VertexShader> prev_vs;
   Microsoft::WRL::ComPtr<ID3D11PixelShader> prev_ps;
   D3D11_PRIMITIVE_TOPOLOGY prev_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   call.context->OMGetRenderTargets(1, &prev_rtv, &prev_dsv);
   call.context->VSGetShader(&prev_vs, nullptr, nullptr);
   call.context->PSGetShader(&prev_ps, nullptr, nullptr);
   call.context->IAGetPrimitiveTopology(&prev_topology);

   {
      call.context->OMSetRenderTargets(1, &mv_rtv, nullptr);
      call.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      Resources::Database::BindShader(call.context, COPY_VS_HASH);
      Resources::Database::BindShader(call.context, DECODE_MVS_HASH);
      call.context->Draw(4, 0);

      if (compressed)
      {
         const D3D11_VIEWPORT render_vp = {0.f, 0.f, float(render_size.x), float(render_size.y), 0.f, 1.f};
         call.context->RSSetViewports(1, &render_vp);
         call.context->OMSetRenderTargets(1, &compressed_rtv, nullptr);
         Resources::Database::BindShader(call.context, COPY_VS_HASH);
         Resources::Database::BindShader(call.context, SR_COMPRESS_HASH);
         call.context->Draw(4, 0);
         if (viewport_count > 0)
            call.context->RSSetViewports(viewport_count, &viewport);
      }

      ID3D11RenderTargetView* restore_rtv = prev_rtv.Get();
      call.context->OMSetRenderTargets(1, &restore_rtv, prev_dsv.Get());
      call.context->VSSetShader(prev_vs.Get(), nullptr, 0);
      call.context->PSSetShader(prev_ps.Get(), nullptr, 0);
      call.context->IASetPrimitiveTopology(prev_topology);
   }

   // UE keeps the depth until the next frame: D3D11 has no states, so its readers at present take it as it is
   Resources::Database::TagResource(call.context, Resources::Database::Scene::DEPTH, depth_res);
   Resources::Database::TagResource(call.context, Resources::Database::Scene::MOTION_VECTORS);
   if (Effects::SR::Draw(call.context, overrides))
   {
      if (compressed && prev_rtv)
      {
         constexpr UINT SR_OUTPUT_SLOT = 15;
         Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prev_srv;
         call.context->PSGetShaderResources(SR_OUTPUT_SLOT, 1, &prev_srv);
         const D3D11_VIEWPORT out_vp = {0.f, 0.f, float(upscaled_size.x), float(upscaled_size.y), 0.f, 1.f};
         // The TAA draw's scissor is the render rect: the copy back covers the whole output
         UINT scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
         std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> prev_scissors = {};
         call.context->RSGetScissorRects(&scissor_count, prev_scissors.data());
         const D3D11_RECT out_scissor = {0, 0, LONG(upscaled_size.x), LONG(upscaled_size.y)};
         ID3D11RenderTargetView* target_rtv = prev_rtv.Get();
         ID3D11ShaderResourceView* srv = sr_out_srv;
         call.context->RSSetViewports(1, &out_vp);
         call.context->RSSetScissorRects(1, &out_scissor);
         call.context->OMSetRenderTargets(1, &target_rtv, nullptr);
         call.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
         Resources::Database::BindShader(call.context, COPY_VS_HASH);
         Resources::Database::BindShader(call.context, SR_DECOMPRESS_HASH);
         call.context->PSSetShaderResources(SR_OUTPUT_SLOT, 1, &srv);
         call.context->Draw(4, 0);

         srv = prev_srv.Get();
         call.context->PSSetShaderResources(SR_OUTPUT_SLOT, 1, &srv);
         call.context->OMSetRenderTargets(1, &target_rtv, prev_dsv.Get());
         call.context->RSSetScissorRects(scissor_count, prev_scissors.data());
         if (viewport_count > 0)
            call.context->RSSetViewports(viewport_count, &viewport);
         call.context->VSSetShader(prev_vs.Get(), nullptr, 0);
         call.context->PSSetShader(prev_ps.Get(), nullptr, 0);
         call.context->IASetPrimitiveTopology(prev_topology);
      }
      if (const GameDeviceData* data = call.device_data->game; data && overrides.dynamic_resolution.value_or(false) && data->found_per_view_globals)
         Resources::Scaling::Begin(call.device);
      call.device_data->MarkPass(PassMarker::Upscaling);
      return Game::DrawResult::Replaced;
   }
   return Game::DrawResult::None;
}

Game::DrawResult OnDrawDofAndMotionBlur(const Game::D3D11::Call& call)
{
   if (!call.device || !call.device_data || call.device_data->HasPass(PassMarker::MainPostProcessing) || !call.device_data->HasPass(PassMarker::Taa))
      return Game::DrawResult::None;
   if (GameDeviceData* data = call.device_data->game)
   {
      if (!data->linear_sampler)
      {
         D3D11_SAMPLER_DESC desc = {};
         desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
         desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
         desc.MaxLOD = D3D11_FLOAT32_MAX;
         call.device->CreateSamplerState(&desc, &data->linear_sampler);
      }
      if (data->linear_sampler)
      {
         ID3D11SamplerState* sampler = data->linear_sampler.Get();
         call.context->PSSetSamplers(0, 1, &sampler);
      }
   }
   return Game::DrawResult::None;
}

// Call 1 draws the scene into "fg_hudless" (FF7R_PostProcess_Scene_<hash>). Call 2 is the game's: its shader reads it and adds
// only the UI (LumaData.GameData.HudlessDrawn). Core composes "fg_hudless" for FG at the present.
Game::DrawResult OnDrawOutputPass(const Game::D3D11::Call& call, bool is_hdr)
{
   if (!::BeginOutputPass(call.device_data, is_hdr) || !call.device || !call.draw)
      return Game::DrawResult::None;
   const uint64_t scene_shader = GetHudlessSceneShader(call.hashes);
   GameDeviceData* const data = call.device_data->game;
   if (!scene_shader || !data || !Resources::Database::HasShader(call.device, scene_shader) || !Resources::Database::HasShader(call.device, COPY_VS_HASH))
      return Game::DrawResult::None;

   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> prev_rtv;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prev_dsv;
   call.context->OMGetRenderTargets(1, &prev_rtv, &prev_dsv);
   if (!prev_rtv)
      return Game::DrawResult::None;
   D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
   prev_rtv->GetDesc(&rtv_desc);
   Microsoft::WRL::ComPtr<ID3D11Resource> output_res;
   prev_rtv->GetResource(&output_res);
   Microsoft::WRL::ComPtr<ID3D11Texture2D> output_tex;
   if (rtv_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || !output_res || FAILED(output_res.As(&output_tex)))
      return Game::DrawResult::None;
   D3D11_TEXTURE2D_DESC output_desc = {};
   output_tex->GetDesc(&output_desc);
   const std::optional<Resources::Database::D3D11::Texture> hudless = Resources::Database::GetTexture(call.device, Resources::Database::Fg::HUDLESS,
      output_desc.Width, output_desc.Height, rtv_desc.Format, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
   ID3D11RenderTargetView* const hudless_rtv = hudless ? hudless->rtv.Get() : nullptr;
   ID3D11ShaderResourceView* const hudless_srv = hudless ? hudless->srv.Get() : nullptr;
   if (!hudless_rtv || !hudless_srv)
      return Game::DrawResult::None;

   // LumaData, written at the scene shader's bind, stays bound for the game's draw: the flag is set first
   data->hudless_drawn = true;
   {
      Microsoft::WRL::ComPtr<ID3D11VertexShader> prev_vs;
      Microsoft::WRL::ComPtr<ID3D11PixelShader> prev_ps;
      D3D11_PRIMITIVE_TOPOLOGY prev_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
      call.context->VSGetShader(&prev_vs, nullptr, nullptr);
      call.context->PSGetShader(&prev_ps, nullptr, nullptr);
      call.context->IAGetPrimitiveTopology(&prev_topology);

      call.context->OMSetRenderTargets(1, &hudless_rtv, nullptr);
      call.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      Resources::Database::BindShader(call.context, COPY_VS_HASH);
      Resources::Database::BindShader(call.context, scene_shader);
      call.context->Draw(4, 0);

      ID3D11RenderTargetView* restore_rtv = prev_rtv.Get();
      call.context->OMSetRenderTargets(1, &restore_rtv, prev_dsv.Get());
      call.context->VSSetShader(prev_vs.Get(), nullptr, 0);
      call.context->PSSetShader(prev_ps.Get(), nullptr, 0);
      call.context->IASetPrimitiveTopology(prev_topology);
   }

   // The game's draw. After a callback's Luma shader Core binds none of the game shader's requests: "fg_hudless" (t15) is bound here.
   constexpr UINT HUDLESS_SLOT = 15;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prev_srv;
   call.context->PSGetShaderResources(HUDLESS_SLOT, 1, &prev_srv);
   ID3D11ShaderResourceView* srv = hudless_srv;
   call.context->PSSetShaderResources(HUDLESS_SLOT, 1, &srv);
   Draw::RunOriginal(call);
   srv = prev_srv.Get();
   call.context->PSSetShaderResources(HUDLESS_SLOT, 1, &srv);
   Resources::Database::TagResource(call.context, Resources::Database::Fg::HUDLESS);
   return Game::DrawResult::Replaced;
}

Game::DrawResult OnDrawOutputHdr(const Game::D3D11::Call& call)
{
   return OnDrawOutputPass(call, true);
}

Game::DrawResult OnDrawOutputSdr(const Game::D3D11::Call& call)
{
   return OnDrawOutputPass(call, false);
}
} // namespace D3D11Events

namespace D3D12Events {
Game::DrawResult OnDrawSsr(const Game::D3D12::Call& call)
{
   if (!IsTemporalSsrEnabled() || !call.device_data || !call.device_data->game)
      return Game::DrawResult::None;
   GameDeviceData::SsrHistory& history = call.device_data->game->ssr_history;
   const std::scoped_lock lock(history.mutex);
   ID3D12Resource* const velocity = Resources::Database::TagBoundSRV(call.command_list, ShaderStage::Pixel, 6, SSR_VELOCITY);
   ID3D12Resource* const reflection = velocity ? Resources::Database::TagBoundRTV(call.command_list, 0, SSR_RAW_TARGET) : nullptr;
   history.velocity_frame = reflection ? call.device_data->GetFrameInfo().timing.frame_index : UINT64_MAX;
   history.velocity_context = call.command_list;
   history.raw_reflection = reflection;
   return Game::DrawResult::None;
}

ID3D12Resource* ResolveTemporalSsr(const Game::D3D12::Call& call, ID3D12Resource* raw, const D3D12_VIEWPORT& viewport, uint2 size, DXGI_FORMAT format)
{
   if (!IsTemporalSsrEnabled() || !call.device_data || !call.device_data->game || viewport.TopLeftX != 0.f || viewport.TopLeftY != 0.f ||
      format != DXGI_FORMAT_R16G16B16A16_FLOAT || size.x > 0xffffu || size.y > 0xffffu)
      return nullptr;

   GameDeviceData::SsrHistory& history = call.device_data->game->ssr_history;
   const std::scoped_lock lock(history.mutex);
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   const auto fallback = [&](SsrFallback reason) -> ID3D12Resource* {
      LogSsrFallback(history, reason, frame);
      return nullptr;
   };
   if (history.resolved_frame == frame)
      return nullptr;
   if (history.velocity_frame != frame)
      return fallback(SsrFallback::NoSsrDraw);
   if (history.velocity_context != call.command_list)
      return fallback(SsrFallback::OtherCommandList);
   if (history.raw_reflection != raw)
      return fallback(SsrFallback::OtherSsrTarget);

   ID3D12Resource* const velocity = Resources::Database::FindResource(call.device, SSR_VELOCITY).resource;
   if (!velocity)
      return fallback(SsrFallback::NoVelocity);
   const D3D12_RESOURCE_DESC velocity_desc = velocity->GetDesc();
   if (velocity_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || velocity_desc.Format != DXGI_FORMAT_R16G16_UNORM ||
      velocity_desc.Width < size.x || velocity_desc.Height < size.y || velocity_desc.DepthOrArraySize != 1 || velocity_desc.SampleDesc.Count != 1)
      return fallback(SsrFallback::VelocityFormat);

   const auto revision = Resources::Database::GetGeneration(call.device);
   if (!revision)
      return fallback(SsrFallback::NoShaderStore);
   const uint64_t generation = *revision;
   const size_t index = frame & 1u;
   const bool history_valid = HasSsrHistory(history, call.device, frame, generation, size);

   constexpr auto RTV = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   const std::optional<Resources::Database::D3D12::Texture> output = Resources::Database::GetTexture(call.device, SSR_HISTORY_COLOR[index], size.x, size.y, format, RTV);
   if (!output || !Resources::Database::GetTexture(call.device, SSR_HISTORY_SURFACE[index], size.x, size.y, format, RTV))
      return fallback(SsrFallback::HistoryTextures);

   if (!Draw::D3D12::DrawFullscreen(call.command_list, {
                                                          .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SSR_FUSED_SHADERS[index], .custom = SsrResolveData(history_valid, size)},
                                                          .target = {.entry = SSR_HISTORY_COLOR[index], .format = format},
                                                          .second_target = {.entry = SSR_HISTORY_SURFACE[index], .format = format},
                                                          .viewport_size = size,
                                                          .expected_generation = revision,
                                                       }))
      return fallback(SsrFallback::DrawFailed);

   RecordSsrHistory(history, frame, generation, size);
   return output->resource;
}

Game::DrawResult OnDrawReflectionEnv(const Game::D3D12::Call& call)
{
   if (!call.device || !call.command_list)
      return Game::DrawResult::None;
   ID3D12Resource* const ssr_res = Resources::Database::TagBoundSRV(call.command_list, ShaderStage::Pixel, 11, SSR_RAW_TARGET);
   if (!ssr_res)
      return Game::DrawResult::None;
   const D3D12_RESOURCE_DESC ssr_desc = ssr_res->GetDesc();
   if (ssr_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || ssr_desc.SampleDesc.Count != 1)
      return Game::DrawResult::None;
   const uint2 ssr_size = {uint32_t(ssr_desc.Width), ssr_desc.Height};
   const std::optional<D3D12_VIEWPORT> viewport = Resources::Scaling::GetViewport(call.command_list);
   const uint2 render_size = viewport && viewport->Width > 0.f && viewport->Height > 0.f
      ? uint2{std::min(uint32_t(viewport->Width + 0.5f), ssr_size.x), std::min(uint32_t(viewport->Height + 0.5f), ssr_size.y)}
      : ssr_size;
   ID3D12Resource* filtered_res = viewport ? ResolveTemporalSsr(call, ssr_res, *viewport, render_size, ssr_desc.Format) : nullptr;
   if (!filtered_res)
   {
      const std::optional<Resources::Database::D3D12::Texture> filtered = Resources::Database::GetTexture(call.device, SSR_FILTERED_TARGET, ssr_size.x,
         ssr_size.y, ssr_desc.Format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
      filtered_res = filtered ? filtered->resource : nullptr;
      if (!filtered_res || !Draw::D3D12::DrawFullscreen(call.command_list, {
                                                                              .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SSR_FILTER_HASH},
                                                                              .target = {.entry = SSR_FILTERED_TARGET, .format = ssr_desc.Format},
                                                                              .viewport_size = render_size,
                                                                           }))
         return Game::DrawResult::None;
   }

   constexpr D3D12_RESOURCE_STATES READ_STATES = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   D3D12_RESOURCE_BARRIER copy_barriers[] = {
      {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {filtered_res, 0, READ_STATES, D3D12_RESOURCE_STATE_COPY_SOURCE}},
      {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {ssr_res, 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST}},
   };
   call.command_list->ResourceBarrier(UINT(std::size(copy_barriers)), copy_barriers);

   D3D12_TEXTURE_COPY_LOCATION dst_loc = {ssr_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
   dst_loc.SubresourceIndex = 0;
   D3D12_TEXTURE_COPY_LOCATION src_loc = {filtered_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
   src_loc.SubresourceIndex = 0;
   const D3D12_BOX copy_box = {0, 0, 0, render_size.x, render_size.y, 1};
   call.command_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, &copy_box);

   for (D3D12_RESOURCE_BARRIER& barrier : copy_barriers)
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   call.command_list->ResourceBarrier(UINT(std::size(copy_barriers)), copy_barriers);
   return Game::DrawResult::None;
}

// Accumulates this frame's light excess over frames for bloom (Luma_FF7R_LightExcess.hlsl). Returns LightExcessDrawn: 1 or 2
// for the history entry it drew, 0 when it couldn't (bloom then adds nothing).
uint32_t ResolveLightExcess(const Game::D3D12::Call& call, GameDeviceData& data, uint32_t width, uint32_t height, uint2 render_size)
{
   const auto revision = Resources::Database::GetGeneration(call.device);
   if (!revision || render_size.x > 0xffffu || render_size.y > 0xffffu)
      return 0;
   constexpr auto RTV = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
   if (!Resources::Database::GetTexture(call.device, LIGHT_EXCESS_HISTORY[0], width, height, LIGHT_EXCESS_HISTORY_FORMAT, RTV) ||
      !Resources::Database::GetTexture(call.device, LIGHT_EXCESS_HISTORY[1], width, height, LIGHT_EXCESS_HISTORY_FORMAT, RTV))
      return 0;

   GameDeviceData::LightExcessHistory& history = data.light_excess_history;
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   const uint64_t generation = *revision;
   const size_t index = frame & 1u;
   const bool history_valid = frame > 0 && history.resolved_frame == frame - 1 && history.generation == generation &&
      history.size.x == render_size.x && history.size.y == render_size.y;
   if (!Draw::D3D12::DrawFullscreen(call.command_list,
          {
             .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = LIGHT_EXCESS_RESOLVE_SHADERS[index], .custom = SsrResolveData(history_valid, render_size)},
             .target = {.entry = LIGHT_EXCESS_HISTORY[index], .format = LIGHT_EXCESS_HISTORY_FORMAT},
             .viewport_size = render_size,
             .expected_generation = revision,
          }))
   {
      history.resolved_frame = UINT64_MAX;
      return 0;
   }
   history = {.resolved_frame = frame, .generation = generation, .size = render_size};
   return uint32_t(index) + 1u;
}

Game::DrawResult OnDrawTaa(const Game::D3D12::Call& call)
{
   if (!call.device || !call.device_data || call.device_data->HasPass(PassMarker::MainPostProcessing))
      return Game::DrawResult::None;
   call.device_data->MarkPass(PassMarker::Taa);

   // Read UE4 CBPerViewGlobal (b1, 4096 bytes) synchronously from the mapped upload heap
   std::array<std::byte, CB_PER_VIEW_GLOBAL_SIZE> cb1_bytes = {};
   if (Resources::Database::ReadBoundCBuffer(call.command_list, ShaderStage::Pixel, 1, cb1_bytes))
      ParsePerViewGlobal(*call.device_data, cb1_bytes);

   ID3D12Resource* const output_res = Resources::Database::TagBoundRTV(call.command_list, 0, Resources::Database::Sr::OUTPUT);
   ID3D12Resource* const depth_res = Resources::Database::TagBoundSRV(call.command_list, ShaderStage::Pixel, 1, Resources::Database::Scene::DEPTH);
   ID3D12Resource* const color_res = Resources::Database::TagBoundSRV(call.command_list, ShaderStage::Pixel, 2, TAA_COLOR_TARGET);
   if (!output_res || !depth_res || !color_res)
      return Game::DrawResult::None;

   const D3D12_RESOURCE_DESC out_desc = output_res->GetDesc();
   const D3D12_RESOURCE_DESC color_desc = color_res->GetDesc();
   const uint2 upscaled_size = {uint32_t(out_desc.Width), out_desc.Height};
   const std::optional<D3D12_VIEWPORT> viewport = Resources::Scaling::GetViewport(call.command_list);
   const uint2 render_size = viewport && viewport->Width > 0.f && viewport->Height > 0.f
      ? uint2{uint32_t(viewport->Width + 0.5f), uint32_t(viewport->Height + 0.5f)}
      : call.device_data->GetResolutions().render;
   const Effects::SR::DrawOverrides overrides = PrepareTaaSr(*call.device_data, render_size, upscaled_size);
   const bool sr_active = Effects::SR::IsActive();
   if (!sr_active && !Effects::FG::ShouldGenerate())
      return Game::DrawResult::None;

   if (!Resources::Database::GetTexture(call.device, Resources::Database::Scene::MOTION_VECTORS, upscaled_size.x, upscaled_size.y, DXGI_FORMAT_R16G16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
      return Game::DrawResult::None;

   if (!Draw::D3D12::DrawFullscreen(call.command_list, {
                                                          .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = DECODE_MVS_HASH},
                                                          .target = {.entry = Resources::Database::Scene::MOTION_VECTORS, .format = DXGI_FORMAT_R16G16_FLOAT},
                                                          .viewport_size = upscaled_size,
                                                       }))
      return Game::DrawResult::None;

   if (GameDeviceData* data = call.device_data->game)
      data->light_excess_drawn = 0;
   // SR gets the scene up to the cap, linear; the energy above it goes to bloom
   const bool capped = sr_active && color_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && color_desc.SampleDesc.Count == 1 &&
      Resources::Database::GetTexture(call.device, Resources::Database::Sr::COLOR, uint32_t(color_desc.Width), color_desc.Height, color_desc.Format,
         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
      Resources::Database::GetTexture(call.device, LIGHT_EXCESS_RAW, uint32_t(color_desc.Width), color_desc.Height, LIGHT_EXCESS_RAW_FORMAT,
         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
      Draw::D3D12::DrawFullscreen(call.command_list, {
                                                        .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SR_CAP_HASH},
                                                        .target = {.entry = Resources::Database::Sr::COLOR, .format = color_desc.Format},
                                                        .second_target = {.entry = LIGHT_EXCESS_RAW, .format = LIGHT_EXCESS_RAW_FORMAT},
                                                        .viewport_size = render_size,
                                                     });
   if (!capped)
      Resources::Database::TagBoundSRV(call.command_list, ShaderStage::Pixel, 2, Resources::Database::Sr::COLOR);

   // A copy: frame generation reads the depth at present, where the game's state of it is unknown (made only while SR or FG runs)
   Resources::Database::TagResource(call.command_list, Resources::Database::Scene::DEPTH, depth_res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
      Resources::Database::Tag::Copy);
   Resources::Database::TagResource(call.command_list, Resources::Database::Scene::MOTION_VECTORS);
   if (Effects::SR::Draw(call.command_list, overrides))
   {
      if (GameDeviceData* data = call.device_data->game; data && capped)
         data->light_excess_drawn = ResolveLightExcess(call, *data, uint32_t(color_desc.Width), color_desc.Height, render_size);
      if (const GameDeviceData* data = call.device_data->game; data && overrides.dynamic_resolution.value_or(false) && data->found_per_view_globals)
         Resources::Scaling::Begin(call.device);
      call.device_data->MarkPass(PassMarker::Upscaling);
      return Game::DrawResult::Replaced;
   }
   return Game::DrawResult::None;
}

// As D3D11's: the scene into "fg_hudless", then the game's draw, whose shader requests it (Core binds it), adds the UI
Game::DrawResult OnDrawOutputPass(const Game::D3D12::Call& call, bool is_hdr)
{
   if (!::BeginOutputPass(call.device_data, is_hdr) || !call.device || !call.draw)
      return Game::DrawResult::None;
   const uint64_t scene_shader = GetHudlessSceneShader(call.hashes);
   GameDeviceData* const data = call.device_data->game;
   if (!scene_shader || !data)
      return Game::DrawResult::None;

   // Abandon the split if allocation or DrawFullscreen view creation fails.
   ID3D12Resource* const output_res = Resources::Database::TagBoundRTV(call.command_list, 0, OUTPUT_TARGET);
   if (!output_res)
      return Game::DrawResult::None;
   const D3D12_RESOURCE_DESC output_desc = output_res->GetDesc();
   const uint2 output_size = {uint32_t(output_desc.Width), output_desc.Height};
   if (output_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || output_desc.SampleDesc.Count != 1)
      return Game::DrawResult::None;
   if (!Resources::Database::GetTexture(call.device, Resources::Database::Fg::HUDLESS, output_size.x, output_size.y, output_desc.Format,
          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
      return Game::DrawResult::None;

   data->hudless_drawn = true;
   if (!Draw::D3D12::DrawFullscreen(call.command_list, {
                                                          .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = scene_shader},
                                                          .target = {.entry = Resources::Database::Fg::HUDLESS, .format = output_desc.Format},
                                                          .viewport_size = output_size,
                                                       }))
   {
      data->hudless_drawn = false;
      return Game::DrawResult::None;
   }
   Resources::Database::TagResource(call.command_list, Resources::Database::Fg::HUDLESS);
   return Game::DrawResult::None;
}

Game::DrawResult OnDrawOutputHdr(const Game::D3D12::Call& call)
{
   return OnDrawOutputPass(call, true);
}

Game::DrawResult OnDrawOutputSdr(const Game::D3D12::Call& call)
{
   return OnDrawOutputPass(call, false);
}
} // namespace D3D12Events

using Settings::EnumIndex;
using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

bool IsHdrMode()
{
   return cb_luma_global_settings.DisplayMode == 1;
}

bool IsRcasVisible()
{
   return Effects::SR::IsActive();
}

#if DEVELOPMENT || TEST
constexpr std::array<std::string_view, 3> TONEMAP_TYPES = {"Vanilla", "Luma (Neutwo)", "Luma (CInf)"};
#else
constexpr std::array<std::string_view, 2> TONEMAP_TYPES = {"Vanilla", "Luma"};
#endif
#if DEVELOPMENT
constexpr std::array<std::string_view, 4> PRELOAD_REACH_MODES = {"Whole Area", "Ring 1", "Rings 1-2", "Next Zone (Directional)"};
#endif

const std::array SETTINGS = {
#if DEVELOPMENT || TEST
   Setting{
      .key = SSR_TEMPORAL_ENABLED.key,
      .label = "Temporal Screen-Space Reflections",
      .tooltip = "Spatially filters and reprojects screen-space reflections with scene motion before compositing. Always on in published "
                 "builds; off here, they're only filtered spatially.",
      .category = "Graphics",
      .game_table = "Graphics",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .source = Settings::Sources::Value{},
   },
#endif
   Setting{
      .key = "FXBloom",
      .label = "Bloom",
      .tooltip = "Bloom strength multiplier. Default is 50.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_bloom, [](float value) { return value * 0.02f; }},
      .live = true,
   },
   Setting{
      .key = "FXVignette",
      .label = "Vignette",
      .tooltip = "Vignette strength multiplier. Default is 50.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_vignette, [](float value) { return value * 0.02f; }},
      .live = true,
   },
   Setting{
      .key = "FXFilmGrain",
      .label = "Film Grain",
      .tooltip = "Film grain strength multiplier. 0 is the vanilla look.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .default_value = 0.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_film_grain_strength, [](float value) { return value * 0.02f; }},
      .live = true,
   },
   Setting{
      .key = "FXRCAS",
      .label = "RCAS Sharpness",
      .tooltip = "RCAS sharpening strength multiplier. 0 is the vanilla look.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .default_value = 33.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_sharpness_strength, [](float value) { return value * 0.01f; }},
      .live = true,
      .is_visible = &IsRcasVisible,
      .disabled_reason = []() -> std::optional<std::string> {
         if (can_sharpen_atomic.load(std::memory_order_relaxed))
            return std::nullopt;
         return "Sharpening runs only when the game renders at the output resolution";
      },
   },
   Setting{
      .key = "FXHDRVideos",
      .label = "HDR Videos",
      .tooltip = "Enable or disable HDR video playback. Default is On.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_hdr_videos},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "TonemapType",
      .label = "Tonemapper",
      .tooltip = "Tone mapping algorithm to use",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .default_value = EnumIndex{1},
      .enum_labels = TONEMAP_TYPES,
      .source = Binding{&cb_luma_global_settings.GameSettings.tonemap_type},
   },
#if DEVELOPMENT
   Setting{
      .key = "NeighbourPreload",
      .label = "Preload Neighboring Zones",
      .tooltip = "Loads the zones beyond the ones the game already keeps around you, their State levels, and the NPCs the current story step can spawn, in the background and hidden, using the game's own zone adjacency. How far it reaches is decided once per area from the RAM available: the whole area when it fits, fewer zones otherwise, nothing when RAM is short. Removes traversal hitches.",
      .category = "Performance",
      .game_table = "Performance",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Settings::Sources::Value{},
   },
   Setting{
      .key = "PreloadReach",
      .label = "Preload Distance",
      .tooltip = "Diagnostic: cap neighbour preloading to Ring 1 or Rings 1-2 instead of the whole area, to compare RAM usage and traversal hitches.",
      .category = "Performance",
      .game_table = "Performance",
      .visibility = Settings::Visibility::Development,
      .default_value = EnumIndex{3},
      .enum_labels = PRELOAD_REACH_MODES,
      .source = Settings::Sources::Value{},
   },
   Setting{
      .key = "PaceLevelVisibility",
      .label = "Pace Level Visibility Changes",
      .tooltip = "Shows and hides streamed levels within one shared time budget per frame (the game's own streaming time limits) instead of letting each level take the whole limit. Spreads the work of a zone change over several frames.",
      .category = "Performance",
      .game_table = "Performance",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Settings::Sources::Value{},
   },
   Setting{
      .key = "SkipContendedPageTrim",
      .label = "Defer Contended Upload Page Release",
      .tooltip = "Experimental: at the end of a frame the DX12 renderer releases one spare upload page, waiting on a lock that streaming threads hold while creating new pages (tens of ms). Skip the release for that frame instead of waiting.",
      .category = "Performance",
      .game_table = "Performance",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Settings::Sources::Value{},
   },
#else
   Setting{
      .key = "PreloadArea",
      .label = "Preload Current Area",
      .tooltip = "Preloads the current area during loading screens to eliminate traversal stutter. Uses more system RAM (automatically RAM-guarded). Off uses resource pooling and visibility pacing only.",
      .category = "Performance",
      .game_table = "Performance",
      .default_value = false,
      .source = Settings::Sources::Value{},
   },
#endif
};

void OnGameSettingChanged(const Settings::Setting& setting, const Settings::Value& value)
{
#if DEVELOPMENT
   const bool* enabled = std::get_if<bool>(&value);
   if (setting.key == "NeighbourPreload" && enabled)
      FF7R::LevelStreaming::SetEnabled(*enabled);
   else if (setting.key == "PreloadReach")
   {
      if (const auto* reach = std::get_if<EnumIndex>(&value))
         FF7R::LevelStreaming::SetMaxRings(reach->value);
   }
   else if (setting.key == "PaceLevelVisibility" && enabled)
      FF7R::LevelStreaming::SetPaceVisibility(*enabled);
   else if (setting.key == "SkipContendedPageTrim" && enabled)
      FF7R::EngineStalls::SetSkipContendedPageTrim(*enabled);
#else
   if (setting.key == "PreloadArea")
   {
      if (const bool* enabled = std::get_if<bool>(&value))
         ApplyPreloadArea(*enabled);
   }
#endif
}

using ShaderDefine = std::pair<std::string_view, std::string_view>;

void AddCustomShader(std::string_view name, std::string_view file, std::string_view entry, std::span<const ShaderDefine> defines = {})
{
   Shaders::Files::AddCustom({.name = name, .file = file, .target = "ps_5_0", .entry = entry, .defines = defines});
}

void RegisterShaders()
{
   AddCustomShader("FF7R_LightExcess_Resolve_A", "Luma_FF7R_LightExcess.hlsl", "resolve_a");
   AddCustomShader("FF7R_LightExcess_Resolve_B", "Luma_FF7R_LightExcess.hlsl", "resolve_b");
   AddCustomShader("FF7R_SR_Compress", "Luma_FF7R_SR_HDR.hlsl", "main_compress");
   AddCustomShader("FF7R_SR_Decompress", "Luma_FF7R_SR_HDR.hlsl", "main_decompress");
   AddCustomShader("FF7R_SR_Cap", "Luma_FF7R_SR_HDR.hlsl", "main_cap");
   AddCustomShader("FF7R_SSR_Fused_A", "Luma_FF7R_SSR_Temporal.hlsl", "resolve_a");
   AddCustomShader("FF7R_SSR_Fused_B", "Luma_FF7R_SSR_Temporal.hlsl", "resolve_b");
#define FF7R_POSTPROCESS_SPLIT(hash, is_hdr) AddCustomShader("FF7R_PostProcess_Scene_" #hash, "Luma_FF7R_PostProcess.hlsl", "main_scene", std::array<ShaderDefine, 1>{{{"_" #hash, "1"}}});
#define FF7R_POSTPROCESS(hash, is_hdr)
#include "PostProcessPermutations.inl"
#undef FF7R_POSTPROCESS_SPLIT
#undef FF7R_POSTPROCESS
}
} // namespace

void Luma::Game::Init()
{
   SetInfo({
      .version = "2.0.0",
      .description = DESCRIPTION,
      .credits = CREDITS,
      .links = LINKS,
   });

   Shaders::Database::SetDebugName("TAA", SHADER_HASHES_TAA);
   Shaders::Database::SetDebugName("Title", SHADER_HASHES_TITLE);
   Shaders::Database::SetDebugName("DoF", SHADER_HASHES_DOF);
   Shaders::Database::SetDebugName("Motion Blur", SHADER_HASHES_MOTION_BLUR);
   Shaders::Database::SetDebugName("Downsample Bloom", SHADER_HASHES_DOWNSAMPLE_BLOOM);
   Shaders::Database::SetDebugName("Downsample Bloom", SHADER_HASHES_DOWNSAMPLE_BLOOM_2);
   Shaders::Database::SetDebugName("Upscale Bloom", SHADER_HASHES_UPSCALE_BLOOM);
   Shaders::Database::SetDebugName("Blur Bloom", SHADER_HASHES_BLUR_BLOOM);
   Shaders::Database::SetDebugName("Apply Bloom", SHADER_HASHES_BLOOM);
   Shaders::Database::SetDebugName("Slowdown Menu", SHADER_HASHES_MENU_SLOWDOWN);
   Shaders::Database::SetDebugName("Upscale and Tonemap", SHADER_HASHES_TONEMAP);
   Shaders::Database::SetDebugName("Velocity Flatten", SHADER_HASHES_VELOCITY_FLATTEN);
   Shaders::Database::SetDebugName("Velocity Gather", SHADER_HASHES_VELOCITY_GATHER);
   Shaders::Database::SetDebugName("Ambient Occlusion", SHADER_HASHES_AMBIENT_OCCLUSION);
   Shaders::Database::SetDebugName("Ambient Occlusion Temporal (SSAO algorithm)", SHADER_HASHES_SSAO_TEMPORAL);
   Shaders::Database::SetDebugName("Ambient Occlusion Denoise 1", SHADER_HASHES_AMBIENT_OCCLUSION_DENOISE_1);
   Shaders::Database::SetDebugName("Ambient Occlusion Denoise 2", SHADER_HASHES_AMBIENT_OCCLUSION_DENOISE_2);
   Shaders::Database::SetDebugName("Reflection Environment", SHADER_HASHES_REFLECTION_ENV);
   Shaders::Database::SetDebugName("Output HDR", SHADER_HASHES_OUTPUT_HDR);
   Shaders::Database::SetDebugName("Output SDR", SHADER_HASHES_OUTPUT_SDR);
   Shaders::Files::AddRedirect("PostProcess_Final", SHADER_HASHES_OUTPUT);
   RegisterShaders();
   Resources::Database::RegisterRuntimeTexture("ff7r_output_target");
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_raw");
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_filtered");
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_velocity");
   // Passes allocate history at their actual viewport size and reject a size change before sampling it.
   using Resources::Database::Invalidation;
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_history_a", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_history_b", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_surface_a", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_surface_b", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_taa_color");
   Resources::Database::RegisterRuntimeTexture("ff7r_light_excess_raw");
   Resources::Database::RegisterRuntimeTexture("ff7r_light_excess_a", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_light_excess_b", Invalidation::SwapchainResize);

   Shaders::Defines::Add({
      .name = "SSAO_ALGORITHM",
      .label = "SSAO Algorithm",
      .tooltip = "AO algorithm\n0 - Original game SSAO\n1 - VBAO",
      .default_value = 1,
      .range = Range{0, 1},
   });
   Engine::UE::EnableResolutionControls();
   Settings::Register(SETTINGS);
   Settings::AddChangeListener(&OnGameSettingChanged);
   Settings::SetDefault(Display::Keys::PAPER_WHITE, 250.f);
   Settings::SetDefault(Display::Keys::UI_PAPER_WHITE, 250.f);
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   SetOptions({
      .cbuffers = {
         .settings_slot = 13,
         .data_slot = 12,
         .update_luma_instance_data = &UpdateLumaInstanceDataCB,
      },
      .bindings = {.static_samplers = true, .track_cbuffers = true},
      .textures = {.load = true},
      .samplers = {.upgrade = true},
      .scaling = {.mode = Resources::Scaling::Mode::ViewportsOnly},
      .resource_pool = {.enabled = true, .pool_default_buffers = true, .pool_streaming_textures = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::Hdr10,
         // The game's own HDR option picks HDR or SDR
         .auto_source = Display::Swapchain::AutoSource::Game},
      .composition = {
         .post_process_space = 1,
         .early_display_encoding = true,
         .vanilla_encoding = 1,
         .gamma_correction = 1,
         .ui_draw_type = 1,
      },
      .sr = {
         .enable = true,
         .hdr = true,
         .inverted_depth = true,
         .firefly_swatter = true,
      },
      .fg = {
         .enable = true,
      },
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
   });
   Resources::Upgrade::SetRules({
      .formats = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R11G11B10_FLOAT},
      .size_filters = Resources::Upgrade::SizeFilters::SwapchainResolution | Resources::Upgrade::SizeFilters::SwapchainAspectRatio |
         Resources::Upgrade::SizeFilters::CustomAspectRatio,
      .custom_aspect_ratios = {16.f / 9.f},
      .lut = {.size = 32, .dimensions = Resources::Upgrade::LutDimensions::_3D},
   });
   SetEvents(Events{
      .on_init_swapchain = &OnInitSwapchain,
      .on_present = &OnPresent,
   });
   SetEvents(D3D11::Events{
      .on_map = &D3D11Events::OnMap,
      .on_unmap = &D3D11Events::OnUnmap,
      .on_update_subresource = &D3D11Events::OnUpdateSubresource,
      .on_shader_draw = {
         {SHADER_HASHES_SSR, &D3D11Events::OnDrawSsr},
         {SHADER_HASHES_REFLECTION_ENV, &D3D11Events::OnDrawReflectionEnv},
         {SHADER_HASHES_TAA, &D3D11Events::OnDrawTaa},
         {SHADER_HASHES_DOF, &D3D11Events::OnDrawDofAndMotionBlur},
         {SHADER_HASHES_MOTION_BLUR, &D3D11Events::OnDrawDofAndMotionBlur},
         {SHADER_HASHES_OUTPUT_HDR, &D3D11Events::OnDrawOutputHdr},
         {SHADER_HASHES_OUTPUT_SDR, &D3D11Events::OnDrawOutputSdr},
      },
   });
   SetEvents(D3D12::Events{
      .on_shader_draw = {
         {SHADER_HASHES_SSR, &D3D12Events::OnDrawSsr},
         {SHADER_HASHES_REFLECTION_ENV, &D3D12Events::OnDrawReflectionEnv},
         {SHADER_HASHES_TAA, &D3D12Events::OnDrawTaa},
         {SHADER_HASHES_OUTPUT_HDR, &D3D12Events::OnDrawOutputHdr},
         {SHADER_HASHES_OUTPUT_SDR, &D3D12Events::OnDrawOutputSdr},
      },
   });
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
