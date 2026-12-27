#include "Luma.hpp"
#include "Shaders/ShaderDefines.hpp"
#include "Display/DisplayKeys.hpp"
#include "Engine/UE/CameraHook.hpp"
#include "Engine/UE/ConsoleEditor.hpp"
#include "Engine/UE/ConsoleManager.hpp"
#include "Engine/UE/EngineVersion.hpp"
#include "Engine/UE/GameSpeedHook.hpp"
#include "Engine/UE/HighDPI.hpp"
#include "Engine/UE/Resolution.hpp"
#include "Engine/UE/SuperResolution.hpp"
#include "Engine/UE/ViewBuffer.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "EngineStalls.hpp"
#include "LevelStreaming.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <optional>
#include <random>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include <wrl/client.h>

using namespace Luma;
namespace UE = Engine::UE;

struct Luma::Game::GameDeviceData
{
   struct UpscalingState
   {
      Math::float2 output_resolution = {1.f, 1.f};
      float resolution_scale = 1.f;
   };

   UE::SuperResolution::State sr;
   UE::ViewBuffer::State views;
   UE::ConsoleTweaks tweaks;
   // Shader generation of the pre-SR pass that compressed the scene, for its inverse. Guarded by sr.mutex.
   std::optional<uint64_t> sr_compressed;
   // The output pass's scene was drawn into "fg_hudless" (LumaData.GameData.HudlessDrawn): its draw adds only the UI
   std::atomic<bool> hudless_drawn = false;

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

constexpr UE::SuperResolution::TAAShaderInfo TAA_INFO = {
   .declared_cbuffer_size = 140,
   .max_texture_register = 4,
   .global_buffer_register_index = 1,
   .clip_to_prev_clip_start_index = 114,
   .has_bytecode_info = true,
};
constexpr uint64_t SSR_FILTER_HASH = "FF7R_SSR_Filter"_h;
// Pre-SR NaN/Inf clamp, 3x3 hue-preserving firefly clamp, and reversible log rolloff (Luma_FF7R_SR_HDR.hlsl)
constexpr uint64_t SR_CAP_HASH = "FF7R_SR_Cap"_h;
constexpr uint64_t SR_DECOMPRESS_HASH = "FF7R_SR_Decompress"_h;
constexpr uint64_t COPY_VS_HASH = "Copy_VS"_h;
// The output pass's target (D3D12), tagged for its size and format
constexpr uint64_t OUTPUT_TARGET = "ff7r_output_target"_h;
constexpr uint64_t SR_DECOMPRESSED_TARGET = "ff7r_sr_decompressed"_h;
constexpr uint64_t SSR_RAW_TARGET = "ff7r_ssr_raw"_h;
constexpr uint64_t SSR_FILTERED_TARGET = "ff7r_ssr_filtered"_h;
constexpr uint64_t SSR_VELOCITY = "ff7r_ssr_velocity"_h;
constexpr std::array SSR_HISTORY_COLOR = {"ff7r_ssr_history_a"_h, "ff7r_ssr_history_b"_h};
constexpr std::array SSR_HISTORY_SURFACE = {"ff7r_ssr_surface_a"_h, "ff7r_ssr_surface_b"_h};
constexpr std::array SSR_TEMPORAL_SHADERS = {"FF7R_SSR_Temporal_A"_h, "FF7R_SSR_Temporal_B"_h};

// SceneColor entering TAA is already EyeAdaptation-normalized (one = diffuse white); passing the View's pre-exposure
// without a world-space exposure texture makes NGX over-expose by 1/PreExposure and clamp at FP16 max.
constexpr Effects::SR::DrawOverrides SR_OVERRIDES = {.pre_exposure = 0.f};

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
   const std::scoped_lock lock(game_data->views.mutex);
   const UE::ViewBuffer::View& view = game_data->views.current;
   data.GameData.ViewportRect = {view.view_rect_min.x, view.view_rect_min.y, float(view.size.x), float(view.size.y)};
   data.GameData.BufferSizeAndInvSize = view.buffer_size_and_inv_size;
   data.GameData.JitterOffset = view.jitter;
   std::ranges::copy(view.clip_to_prev, data.GameData.ClipToPrevClip);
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
   FF7R::LevelStreaming::SetMaxRings(Settings::Get<int32_t>("PreloadReach"));
   FF7R::LevelStreaming::SetPaceVisibility(Settings::Get<bool>("PaceLevelVisibility"));
   FF7R::EngineStalls::SetSkipContendedPageTrim(Settings::Get<bool>("SkipContendedPageTrim"));
#else
   ApplyPreloadArea(Settings::Get<bool>("PreloadArea"));
#endif
}

bool PrepareSlate()
{
   static const bool changed = UE::HighDPI::Prepare(UE::GetStaticVersion().Value());
   return changed;
}

std::vector<Trace::PropertyEntry> CollectUnrealStatus()
{
   const auto version = UE::GetVersion();
   return {
      {"EngineVersion", "", version.ToString(), version.IsValid() ? "ok" : "warning"},
      {"ConsoleManager", "", UE::Console::GetManager() ? "Found" : "NotFound", UE::Console::GetManager() ? "ok" : "warning"},
      {"HighDPI", "", std::string(UE::HighDPI::GetStatus()), ""},
      {"ViewBuffer", "", UE::ViewBuffer::GetStatus(), ""},
      {"SuperResolution", "", UE::SuperResolution::GetStatus(), ""},
      {"GameSpeedHook", "", std::string(UE::GameSpeedHook::GetStatus()), ""},
      {"Resolution", "", UE::GetResolutionStatus(), ""},
      {"ConsoleTweaks", "", UE::GetConsoleTweaksStatus(), ""},
      {"CameraHook", "", std::string(UE::CameraHook::GetStatus()), ""},
   };
}

void OnInitSwapchain(DeviceData& device_data, IDXGISwapChain* chain, bool)
{
   static std::once_flag ue_init_once;
   std::call_once(ue_init_once, [chain] {
      UE::ApplyResolutionControls();
      ApplyLiveSettings();
      FF7R::LevelStreaming::Install();
      FF7R::EngineStalls::Install();
      DXGI_SWAP_CHAIN_DESC desc{};
      if (chain && PrepareSlate() && SUCCEEDED(chain->GetDesc(&desc)))
         UE::HighDPI::Refresh(desc.OutputWindow);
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
   const auto version = UE::GetVersion();
   UE::UpdateDynamicResolution(device_data);
   if (GameDeviceData* data = device_data.game)
   {
      data->hudless_drawn = false;
      UE::SuperResolution::Present(data->sr, device_data);
      UE::ViewBuffer::Present(data->views);
      UE::UpdateConsoleTweaks(data->tweaks, device_data.GetResolutions().output, Effects::SR::IsActive(), Settings::IsEnabled());
   }
   UE::GameSpeedHook::Update();
   UE::CameraHook::Update(version);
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

void PrepareTaaSr(DeviceData& device_data, uint2 render_size, uint2 upscaled_size)
{
   const Math::float2 upscaled_resolution = ToFloat(upscaled_size);
   device_data.game->SetUpscaling(upscaled_resolution, float(render_size.x) / float(upscaled_size.x));

   const bool sharpen_ok = ToFloat(device_data.GetResolutions().output) == upscaled_resolution;
   can_sharpen_atomic.store(sharpen_ok, std::memory_order_relaxed);
   const float can_sharpen = sharpen_ok ? 1.f : 0.f;
   if (cb_luma_global_settings.GameSettings.can_sharpen != can_sharpen)
   {
      cb_luma_global_settings.GameSettings.can_sharpen = can_sharpen;
      Resources::LumaCBuffers::MarkSettingsDirty();
   }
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
// (FF7R_SSR_Filter runs in place of FF7R_SSR_Temporal_*).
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

Resources::Database::CustomData SrCapData(uint2 size, bool compress)
{
   const bool valid_size = size.x <= 0xffffu && size.y <= 0xffffu;
   return {.custom_data_1 = uint32_t(compress), .custom_data_2 = valid_size ? (size.x | (size.y << 16)) : 0u};
}

template <typename Call>
Game::DrawResult OnDrawTaa(const Call& call)
{
   if (!call.device || !call.device_data || !call.device_data->game || call.device_data->HasPass(PassMarker::MainPostProcessing))
      return Game::DrawResult::None;
   call.device_data->MarkPass(PassMarker::Taa);
   return UE::SuperResolution::DrawPass(call.device_data->game->sr, call.device_data->game->views, call);
}

namespace D3D11Events {

Game::DrawResult OnDrawSsr(const Game::D3D11::Call& call)
{
   if (!call.device_data || !call.device_data->game)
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
   state.mask = Draw::FULLSCREEN_PASS;
   state.mask.shader_resource_slots = {0, 18}; // Velocity at t13 and both history pairs at t14-t17.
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
   if (state.viewport_count > 0 && prev_vp.TopLeftX == 0.f && prev_vp.TopLeftY == 0.f &&
      ssr_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && render_size.x <= 0xffffu && render_size.y <= 0xffffu &&
      Resources::Database::HasShader(call.device, SSR_TEMPORAL_SHADERS[index]))
   {
      lock.lock();
      if (history.velocity_frame == frame && history.velocity_context == call.context && history.raw_reflection == ssr_res && history.resolved_frame != frame)
      {
         Microsoft::WRL::ComPtr<ID3D11Texture2D> velocity;
         const auto velocity_res = Resources::Database::FindResource(call.device, SSR_VELOCITY).resource;
         const auto revision = Resources::Database::GetGeneration(call.device);
         if (revision && velocity_res && SUCCEEDED(velocity_res->QueryInterface(IID_PPV_ARGS(velocity.GetAddressOf()))))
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
                  shader = SSR_TEMPORAL_SHADERS[index];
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
   Trace::Capture::RecordLumaPass(call.context, guide ? "Luma_FF7R_SSR_Temporal" : "Luma_FF7R_SSR_Filter", shader);

   Draw::D3D11::Restore(call.context, state);

   const D3D11_BOX copy_box = {0, 0, 0, render_size.x, render_size.y, 1};
   call.context->CopySubresourceRegion(ssr_tex.Get(), 0, 0, 0, 0, filtered_tex, 0, &copy_box);
   if (guide && Resources::Database::GetGeneration(call.device) == generation)
      RecordSsrHistory(history, frame, generation, render_size);
   return Game::DrawResult::None;
}

// SR gets the NaN/Inf-clamped scene, with optional 3x3 hue-preserving firefly clamp and reversible log rolloff
std::optional<Effects::SR::DrawOverrides> PreSr(const Game::D3D11::Call& call, const UE::SuperResolution::PassD3D11& pass)
{
   PrepareTaaSr(*call.device_data, pass.render_size, pass.output_size);
   std::optional<uint64_t>& compressed = call.device_data->game->sr_compressed;
   compressed.reset();

   constexpr UINT BIND = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
   D3D11_TEXTURE2D_DESC color_desc = {};
   pass.color->GetDesc(&color_desc);
   const std::optional<Resources::Database::D3D11::Texture> color = Resources::Database::GetTexture(call.device, Resources::Database::Sr::COLOR,
      color_desc.Width, color_desc.Height, color_desc.Format, BIND);
   if (color && Settings::Get<bool>("SRLogRolloff") && Resources::Database::HasShader(call.device, SR_DECOMPRESS_HASH))
   {
      D3D11_TEXTURE2D_DESC output_desc = {};
      pass.output->GetDesc(&output_desc);
      if (Resources::Database::GetTexture(call.device, SR_DECOMPRESSED_TARGET, output_desc.Width, output_desc.Height, output_desc.Format, BIND))
         compressed = Resources::Database::GetGeneration(call.device);
   }
   if (!color || !Draw::D3D11::DrawFullscreen(call.context, {
                                                               .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SR_CAP_HASH, .custom = SrCapData(pass.render_size, compressed.has_value())},
                                                               .target = color->rtv.Get(),
                                                               .viewport_size = pass.render_size,
                                                            }))
   {
      compressed.reset();
      Resources::Database::TagResource(call.context, Resources::Database::Sr::COLOR, pass.color);
   }
   return SR_OVERRIDES;
}

uint64_t PostSr(const Game::D3D11::Call& call, const UE::SuperResolution::PassD3D11& pass)
{
   if (!call.device_data->game->sr_compressed)
      return 0;
   const std::optional<Resources::Database::D3D11::Texture> decompressed = Resources::Database::FindTexture(call.device, SR_DECOMPRESSED_TARGET);
   Draw::StateMask mask = Draw::FULLSCREEN_PASS;
   mask.shader_resource_slots = {0, 16};
   const bool drawn = decompressed && Draw::D3D11::DrawFullscreen(call.context, {
                                                                                   .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SR_DECOMPRESS_HASH},
                                                                                   .target = decompressed->rtv.Get(),
                                                                                   .viewport_size = pass.output_size,
                                                                                   .state_mask = mask,
                                                                                });
   return drawn ? SR_DECOMPRESSED_TARGET : 0;
}

Game::DrawResult OnDrawDofAndMotionBlur(const Game::D3D11::Call& call)
{
   if (!call.device || !call.device_data || call.device_data->HasPass(PassMarker::MainPostProcessing) || !call.device_data->HasPass(PassMarker::Taa))
      return Game::DrawResult::None;
   if (ID3D11SamplerState* sampler = Resources::Database::GetSampler(call.device, Resources::Bindings::StaticSampler::LinearClamp))
      call.context->PSSetSamplers(0, 1, &sampler);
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
   if (!call.device_data || !call.device_data->game)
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

Microsoft::WRL::ComPtr<ID3D12Resource> ResolveTemporalSsr(const Game::D3D12::Call& call, ID3D12Resource* raw, const D3D12_VIEWPORT& viewport, uint2 size, DXGI_FORMAT format)
{
   if (!call.device_data || !call.device_data->game || viewport.TopLeftX != 0.f || viewport.TopLeftY != 0.f ||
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

   const auto velocity = Resources::Database::FindResource(call.device, SSR_VELOCITY).resource;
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
                                                          .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SSR_TEMPORAL_SHADERS[index], .custom = SsrResolveData(history_valid, size)},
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
   Microsoft::WRL::ComPtr<ID3D12Resource> filtered_res = viewport ? ResolveTemporalSsr(call, ssr_res, *viewport, render_size, ssr_desc.Format) : nullptr;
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
         .Transition = {filtered_res.Get(), 0, READ_STATES, D3D12_RESOURCE_STATE_COPY_SOURCE}},
      {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {ssr_res, 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST}},
   };
   call.command_list->ResourceBarrier(UINT(std::size(copy_barriers)), copy_barriers);

   D3D12_TEXTURE_COPY_LOCATION dst_loc = {ssr_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
   dst_loc.SubresourceIndex = 0;
   D3D12_TEXTURE_COPY_LOCATION src_loc = {filtered_res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
   src_loc.SubresourceIndex = 0;
   const D3D12_BOX copy_box = {0, 0, 0, render_size.x, render_size.y, 1};
   call.command_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, &copy_box);

   for (D3D12_RESOURCE_BARRIER& barrier : copy_barriers)
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   call.command_list->ResourceBarrier(UINT(std::size(copy_barriers)), copy_barriers);
   return Game::DrawResult::None;
}

std::optional<Effects::SR::DrawOverrides> PreSr(const Game::D3D12::Call& call, const UE::SuperResolution::PassD3D12& pass)
{
   PrepareTaaSr(*call.device_data, pass.render_size, pass.output_size);
   std::optional<uint64_t>& compressed = call.device_data->game->sr_compressed;
   compressed.reset();

   constexpr D3D12_RESOURCE_STATES READ_STATES = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   const D3D12_RESOURCE_DESC color_desc = pass.color->GetDesc();
   const bool has_color = Resources::Database::GetTexture(call.device, Resources::Database::Sr::COLOR, uint32_t(color_desc.Width), color_desc.Height,
      color_desc.Format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
                             .has_value();
   if (has_color && Settings::Get<bool>("SRLogRolloff"))
   {
      const D3D12_RESOURCE_DESC output_desc = pass.output->GetDesc();
      if (Resources::Database::GetTexture(call.device, SR_DECOMPRESSED_TARGET, uint32_t(output_desc.Width), output_desc.Height, output_desc.Format,
             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, READ_STATES))
         compressed = Resources::Database::GetGeneration(call.device);
   }
   if (!has_color || !Draw::D3D12::DrawFullscreen(call.command_list, {
                                                                        .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SR_CAP_HASH, .custom = SrCapData(pass.render_size, compressed.has_value())},
                                                                        .target = {.entry = Resources::Database::Sr::COLOR, .format = color_desc.Format},
                                                                        .viewport_size = pass.render_size,
                                                                        .expected_generation = compressed,
                                                                     }))
   {
      compressed.reset();
      Resources::Database::TagResource(call.command_list, Resources::Database::Sr::COLOR, pass.color, pass.color_state);
   }
   return SR_OVERRIDES;
}

uint64_t PostSr(const Game::D3D12::Call& call, const UE::SuperResolution::PassD3D12& pass)
{
   const std::optional<uint64_t> compressed = call.device_data->game->sr_compressed;
   const bool drawn = compressed && Draw::D3D12::DrawFullscreen(call.command_list, {
                                                                                      .shaders = {.vertex_shader = COPY_VS_HASH, .pixel_shader = SR_DECOMPRESS_HASH},
                                                                                      .target = {.entry = SR_DECOMPRESSED_TARGET, .format = pass.output->GetDesc().Format},
                                                                                      .viewport_size = pass.output_size,
                                                                                      .expected_generation = compressed,
                                                                                   });
   return drawn ? SR_DECOMPRESSED_TARGET : 0;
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

void OnInitDevice(DeviceData& device_data)
{
   PrepareSlate();
   UE::ViewBuffer::Install();
   GameDeviceData* const data = device_data.game;
   if (!data)
      return;
   data->sr.hooks = {
      .pre_sr = &D3D11Events::PreSr,
      .pre_sr_d3d12 = &D3D12Events::PreSr,
      .post_sr = &D3D11Events::PostSr,
      .post_sr_d3d12 = &D3D12Events::PostSr,
   };
   for (const uint32_t hash : SHADER_HASHES_TAA)
      UE::SuperResolution::TrackKnown(data->sr, hash, TAA_INFO);
}

void OnDestroyDevice(DeviceData& device_data)
{
   if (device_data.game)
      UE::UpdateConsoleTweaks(device_data.game->tweaks, {}, false, false);
}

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
      .key = "SRFireflyClamp",
      .label = "SR Firefly Clamp",
      .tooltip = "Clamps isolated sub-pixel HDR spikes (fireflies) before Super Resolution while preserving continuous 1-pixel lines and hue.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.sr_firefly_clamp},
      .live = true,
      .is_visible = &IsRcasVisible,
   },
   Setting{
      .key = "SRFireflyMargin",
      .label = "SR Firefly Margin",
      .tooltip = "Multiplier on the second-brightest surrounding neighbor for the 3x3 hue-preserving firefly clamp.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .visibility = Settings::Visibility::Test,
      .default_value = 1.5f,
      .range = Range{1.0f, 4.0f},
      .format = "%.2f",
      .source = Binding{&cb_luma_global_settings.GameSettings.sr_firefly_margin},
      .live = true,
      .is_visible = &IsRcasVisible,
   },
   Setting{
      .key = "SRLogRolloff",
      .label = "SR Log Rolloff",
      .tooltip = "Applies a reversible C1-continuous hue-preserving log shoulder around Super Resolution so extreme HDR highlights compress before SR and restore cleanly afterward.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.sr_log_rolloff},
      .live = true,
      .is_visible = &IsRcasVisible,
   },
   Setting{
      .key = "SRLogKnee",
      .label = "SR Log Knee",
      .tooltip = "Linear knee for the reversible log rolloff. Values at or below the knee are bit-identical.",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .visibility = Settings::Visibility::Test,
      .default_value = 2.0f,
      .range = Range{0.5f, 16.0f},
      .format = "%.2f",
      .source = Binding{&cb_luma_global_settings.GameSettings.sr_log_knee},
      .live = true,
      .is_visible = &IsRcasVisible,
   },
   Setting{
      .key = "SRLogScale",
      .label = "SR Log Scale",
      .tooltip = "Log compression scale s for the reversible log rolloff (lower values compress bright highlights more strongly).",
      .category = "Post Processing",
      .game_table = "PostProcessing",
      .visibility = Settings::Visibility::Test,
      .default_value = 2.0f,
      .range = Range{0.5f, 8.0f},
      .format = "%.2f",
      .source = Binding{&cb_luma_global_settings.GameSettings.sr_log_scale},
      .live = true,
      .is_visible = &IsRcasVisible,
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
      .default_value = CB::TONEMAP_TYPE_NEUTWO,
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
      .default_value = 3,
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
      if (const auto* reach = std::get_if<int32_t>(&value))
         FF7R::LevelStreaming::SetMaxRings(*reach);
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
   AddCustomShader("FF7R_SR_Cap", "Luma_FF7R_SR_HDR.hlsl", "main_cap");
   AddCustomShader("FF7R_SR_Decompress", "Luma_FF7R_SR_HDR.hlsl", "main_decompress");
   AddCustomShader("FF7R_SSR_Temporal_A", "Luma_FF7R_SSR_Temporal.hlsl", "resolve_a");
   AddCustomShader("FF7R_SSR_Temporal_B", "Luma_FF7R_SSR_Temporal.hlsl", "resolve_b");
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
   Resources::Database::RegisterRuntimeTexture("ff7r_sr_decompressed");
   using Resources::Database::Invalidation;
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_raw");
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_filtered");
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_velocity");
   // Passes allocate history at their actual viewport size and reject a size change before sampling it.
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_history_a", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_history_b", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_surface_a", Invalidation::SwapchainResize);
   Resources::Database::RegisterRuntimeTexture("ff7r_ssr_surface_b", Invalidation::SwapchainResize);

   Shaders::Defines::Add({
      .name = "SSAO_ALGORITHM",
      .label = "SSAO Algorithm",
      .tooltip = "AO algorithm\n0 - Original game SSAO\n1 - VBAO",
      .default_value = 1,
      .range = Range{0, 1},
   });
   UE::EnableResolutionControls();
   UE::SuperResolution::Register();
   UE::CameraHook::Register();
   UE::HighDPI::Register();
   UE::GameSpeedHook::Register();
   UE::RegisterConsoleTweaks();
   Trace::RegisterPropertyProvider("Unreal Engine", &CollectUnrealStatus);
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
      .bindings = {.static_samplers = true, .track_cbuffers = true, .track_compute = true},
      .textures = {.load = true},
      .samplers = {.upgrade = true},
      .scaling = {.mode = Resources::Scaling::Mode::ViewportsOnly},
      .resource_pool = {.enabled = true, .pool_default_buffers = true, .pool_streaming_textures = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::Hdr10,
         // The game's own HDR option picks HDR or SDR
         .auto_source = Display::Swapchain::AutoSource::Game,
         .force_dpi_aware = true},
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
      .on_init_device = &OnInitDevice,
      .on_destroy_device = &OnDestroyDevice,
      .on_init_swapchain = &OnInitSwapchain,
      .on_present = &OnPresent,
      .on_draw_development = [](DeviceData&) { UE::Console::DrawEditor(); },
   });
   SetEvents(D3D11::Events{
      .on_init_buffer = &UE::ViewBuffer::OnInitBuffer,
      .on_map = &UE::ViewBuffer::OnMap,
      .on_unmap = &UE::ViewBuffer::OnUnmap,
      .on_shader_draw = {
         {SHADER_HASHES_SSR, &D3D11Events::OnDrawSsr},
         {SHADER_HASHES_REFLECTION_ENV, &D3D11Events::OnDrawReflectionEnv},
         {SHADER_HASHES_TAA, &OnDrawTaa<D3D11::Call>},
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
         {SHADER_HASHES_TAA, &OnDrawTaa<D3D12::Call>},
         {SHADER_HASHES_OUTPUT_HDR, &D3D12Events::OnDrawOutputHdr},
         {SHADER_HASHES_OUTPUT_SDR, &D3D12Events::OnDrawOutputSdr},
      },
   });
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
