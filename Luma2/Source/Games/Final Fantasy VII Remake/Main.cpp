#include "Luma.hpp"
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
   Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_sampler;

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
using Game::cb_luma_global_settings;
using Game::GameDeviceData;

constexpr float PI = 3.14159265358979323846f;
constexpr uint32_t CB_PER_VIEW_GLOBAL_SIZE = 4096;
constexpr uint64_t DECODE_MVS_HASH = "Luma_MotionVec_UE4_Decode"_h;
constexpr uint64_t COPY_VS_HASH = "Luma_Copy_VS"_h;
// The output pass's target (D3D12), tagged for its size and format
constexpr uint64_t OUTPUT_TARGET = "ff7r_output_target"_h;

std::atomic<bool> can_sharpen_atomic = true;

// The About text and credits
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

// The game's shaders by hash, each with a debug name (Init)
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
// into "fg_hudless" first (Luma_FF7R_PostProcess_Scene_<hash>), for FG, and then only add the UI.
struct PostProcessPermutation
{
   uint32_t hash = 0;
   bool is_hdr = false;
   uint64_t scene_shader = 0; // 0 when it can't split
};

constexpr PostProcessPermutation POSTPROCESS_PERMUTATIONS[] = {
#define FF7R_POSTPROCESS_SPLIT(hash, is_hdr) {0x##hash, is_hdr, "Luma_FF7R_PostProcess_Scene_" #hash ""_h},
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

   const Camera camera = {.jitter_pixels = {f[118].x * float(render_size.x) * 0.5f, f[118].y * float(render_size.y) * -0.5f},
      .vert_fov = vert_fov,
      .near_plane = near_plane,
      .far_plane = FLT_MAX,
      .camera_cut = f[140].y != 0.f};
   device_data.SetRenderResolution(render_size, &camera);
   data.found_per_view_globals = true;
   return true;
}

// Called at every draw with a Luma shader (LumaData is uploaded when its bytes change)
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
}

constexpr std::array<Engine::UE::Console::CVar, 5> STREAMING_CVARS = {{
   {L"r.Streaming.AmortizeCPUToGPUCopy", int32_t(1), Engine::UE::Console::ApplyMode::Set, true},
   {L"r.Streaming.MaxNumTexturesToStreamPerFrame", int32_t(3), Engine::UE::Console::ApplyMode::Set, true},
   {L"r.Streaming.NumStaticComponentsProcessedPerFrame", int32_t(3), Engine::UE::Console::ApplyMode::Set, true},
   {L"r.RenderTargetPoolMin", int32_t(1000), Engine::UE::Console::ApplyMode::Set, true},
   {L"s.AsyncLoadingTimeLimit", 0.1f, Engine::UE::Console::ApplyMode::Set, true},
}};

int32_t ComputeStreamingPoolMb(uint64_t vram_budget_mb, int32_t current_pool_mb)
{
   if (vram_budget_mb == 0)
      return current_pool_mb;

   double target = 0.0;
   if (vram_budget_mb <= 4096)
      target = double(vram_budget_mb) * 0.50;
   else if (vram_budget_mb <= 8192)
      target = double(vram_budget_mb) * 0.55;
   else
   {
      // Leave at least 3.5 GB (or 35% of budget) for render targets, DLSS/FG, OS, and non-streaming textures
      const double by_fraction = double(vram_budget_mb) * 0.65;
      const double by_reserve = double(vram_budget_mb) - 3584.0;
      target = std::min(by_fraction, by_reserve);
   }

   int32_t computed = int32_t(std::floor(target / 64.0) * 64.0);
   computed = std::clamp(computed, 1024, 10240);
   return std::max(computed, current_pool_mb);
}

void ApplyStreamingCVars()
{
   if (!Engine::UE::Console::GetManager())
      return;

   const int32_t current_pool = Engine::UE::Console::Get<int32_t>(L"r.Streaming.PoolSize").value_or(0);
   uint64_t vram_budget_mb = 0;
   int32_t target_pool = 0;
   if (const auto mem = System::DXGI::QueryVideoMemory())
   {
      vram_budget_mb = mem->budget_mb;
      target_pool = ComputeStreamingPoolMb(mem->budget_mb, current_pool);
   }

   std::vector<Engine::UE::Console::CVar> cvars;
   cvars.reserve(STREAMING_CVARS.size() + 4);
   if (target_pool > 0)
   {
      cvars.push_back({L"r.Streaming.UseFixedPoolSize", int32_t(0), Engine::UE::Console::ApplyMode::Set, true});
      cvars.push_back({L"r.Streaming.LimitPoolSizeToVRAM", int32_t(0), Engine::UE::Console::ApplyMode::Set, true});
      cvars.push_back({L"r.Streaming.PoolSize", target_pool, Engine::UE::Console::ApplyMode::Set, true});
   }
   const int32_t effective_pool = target_pool > 0 ? target_pool : current_pool;
   const float hidden_scale = effective_pool >= 6144 ? 1.0f : 0.75f;
   cvars.push_back({L"r.Streaming.HiddenPrimitiveScale", hidden_scale, Engine::UE::Console::ApplyMode::Set, true});
   cvars.insert(cvars.end(), STREAMING_CVARS.begin(), STREAMING_CVARS.end());

   const Engine::UE::Console::ApplyResult result = Engine::UE::Console::Apply(cvars);
   if (result.applied > 0)
   {
      Log::Info("FF7R: applied {} streaming/stutter cvars (VRAM budget {} MB, PoolSize {} -> {} MB)",
         result.applied, vram_budget_mb, current_pool, target_pool);
   }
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

void OnInitSwapchain(Device device)
{
   static std::once_flag ue_init_once;
   std::call_once(ue_init_once, [] {
      ApplyStreamingCVars();
      Engine::UE::ApplyResolutionControls();
      ApplyLiveSettings();
      FF7R::LevelStreaming::Install();
      FF7R::EngineStalls::Install();
   });

   DeviceData* device_data = Game::GetDeviceData(device);
   if (!device_data || !device_data->game)
      return;
   const Math::float2 output_resolution = ToFloat(device_data->GetResolutions().output);
   device_data->game->SetUpscaling(output_resolution, 1.f);
   can_sharpen_atomic.store(true, std::memory_order_relaxed);
   cb_luma_global_settings.GameSettings.can_sharpen = 1.f;
   Game::MarkLumaSettingsDirty();
}

void OnPresent(Device device)
{
   if (GameDeviceData* data = Game::GetGameDeviceData(device))
   {
      data->found_per_view_globals = false;
      data->hudless_drawn = false;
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
   Game::Resources::Scaling::End(device_data->device);
   device_data->MarkPass(PassMarker::Upscaling);
   device_data->MarkPass(PassMarker::MainPostProcessing);
   Game::Display::SetHdr(is_hdr);
   return true;
}

// The scene shader the output pass draws into "fg_hudless" first, for FG. 0 if it doesn't split.
template <size_t N>
uint64_t GetHudlessSceneShader(const std::array<uint32_t, N>& hashes)
{
   if (!Game::Effects::FG::ShouldGenerate())
      return 0;
   return FindPostProcessSceneShader(hashes[size_t(ShaderStage::Pixel)]);
}

Game::Effects::SR::DrawOverrides PrepareTaaSr(DeviceData& device_data, uint2 render_size, uint2 upscaled_size)
{
   device_data.SetRenderResolution(render_size);
   Game::Resources::Scaling::SetTargetResolution(device_data.device, upscaled_size);
   Game::Effects::SR::DrawOverrides overrides;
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
      overrides.settings_render_size = Game::Effects::SR::FindClosestIntegerResolutionForAspectRatio(
         double(upscaled_size.x) * sr_scale, double(upscaled_size.y) * sr_scale, aspect);
      overrides.dynamic_resolution = data->drs_active;

      const Math::float2 output_resolution = ToFloat(device_data.GetResolutions().output);
      const bool sharpen_ok = output_resolution == upscaled_resolution;
      can_sharpen_atomic.store(sharpen_ok, std::memory_order_relaxed);
      const float can_sharpen = sharpen_ok ? 1.f : 0.f;
      if (cb_luma_global_settings.GameSettings.can_sharpen != can_sharpen)
      {
         cb_luma_global_settings.GameSettings.can_sharpen = can_sharpen;
         Game::MarkLumaSettingsDirty();
      }
   }
   return overrides;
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
   DeviceData* device_data = device ? Game::GetDeviceData(device.Get()) : nullptr;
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
   if (DeviceData* device_data = device ? Game::GetDeviceData(device.Get()) : nullptr)
      ParsePerViewGlobal(*device_data, std::span(data, CB_PER_VIEW_GLOBAL_SIZE));
   return false;
}

bool OnUpdateSubresource(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT, const D3D11_BOX*, const void* data, UINT, UINT, UINT)
{
   if (!data)
      return false;
   Microsoft::WRL::ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   DeviceData* device_data = device ? Game::GetDeviceData(device.Get()) : nullptr;
   if (!device_data || !device_data->game || device_data->game->found_per_view_globals)
      return false;
   if (IsPerViewGlobalBuffer(resource))
      ParsePerViewGlobal(*device_data, std::span(static_cast<const std::byte*>(data), CB_PER_VIEW_GLOBAL_SIZE));
   return false;
}

void OnInitSwapchain(IDXGISwapChain*, ID3D11Device* device, bool)
{
   ::OnInitSwapchain(device);
}

void OnPresent(IDXGISwapChain*, ID3D11Device* device)
{
   ::OnPresent(device);
}

Game::DrawResult OnDrawTaa(const Game::D3D11::Call& call)
{
   if (!call.device || !call.device_data || call.device_data->HasPass(PassMarker::MainPostProcessing))
      return Game::DrawResult::None;
   call.device_data->MarkPass(PassMarker::Taa);

   ID3D11Resource* const output_res = Game::TagBoundRTV(call, 0, Game::Resources::Database::Sr::OUTPUT);
   ID3D11Resource* const depth_res = Game::TagBoundSRV(call, ShaderStage::Pixel, 1, Game::Resources::Database::Scene::DEPTH);
   ID3D11Resource* const color_res = Game::TagBoundSRV(call, ShaderStage::Pixel, 2, Game::Resources::Database::Sr::COLOR);
   if (!output_res || !depth_res || !color_res)
      return Game::DrawResult::None;

   Microsoft::WRL::ComPtr<ID3D11Texture2D> output_tex;
   if (FAILED(output_res->QueryInterface(IID_PPV_ARGS(&output_tex))))
      return Game::DrawResult::None;
   D3D11_TEXTURE2D_DESC out_desc = {};
   output_tex->GetDesc(&out_desc);
   const uint2 upscaled_size = {out_desc.Width, out_desc.Height};

   UINT viewport_count = 1;
   D3D11_VIEWPORT viewport = {};
   call.context->RSGetViewports(&viewport_count, &viewport);
   const uint2 render_size = viewport_count > 0 && viewport.Width > 0.f && viewport.Height > 0.f
      ? uint2{uint32_t(viewport.Width + 0.5f), uint32_t(viewport.Height + 0.5f)}
      : upscaled_size;
   const Game::Effects::SR::DrawOverrides overrides = PrepareTaaSr(*call.device_data, render_size, upscaled_size);
   if ((!Game::Effects::SR::IsActive() && !Game::Effects::FG::ShouldGenerate()) || !Game::HasLumaShader(call.device, DECODE_MVS_HASH) ||
      !Game::HasLumaShader(call.device, COPY_VS_HASH))
      return Game::DrawResult::None;

   // Decode UE4 motion vectors into the managed Scene::MOTION_VECTORS texture (SR and FG read it)
   if (!Game::EnsureTexture(call.device, Game::Resources::Database::Scene::MOTION_VECTORS, upscaled_size.x, upscaled_size.y, DXGI_FORMAT_R16G16_FLOAT,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE))
      return Game::DrawResult::None;
   ID3D11RenderTargetView* const mv_rtv = Game::GetRTV(call.device, Game::Resources::Database::Scene::MOTION_VECTORS);
   if (!mv_rtv)
      return Game::DrawResult::None;

   {
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> prev_rtv;
      Microsoft::WRL::ComPtr<ID3D11DepthStencilView> prev_dsv;
      Microsoft::WRL::ComPtr<ID3D11VertexShader> prev_vs;
      Microsoft::WRL::ComPtr<ID3D11PixelShader> prev_ps;
      D3D11_PRIMITIVE_TOPOLOGY prev_topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
      call.context->OMGetRenderTargets(1, &prev_rtv, &prev_dsv);
      call.context->VSGetShader(&prev_vs, nullptr, nullptr);
      call.context->PSGetShader(&prev_ps, nullptr, nullptr);
      call.context->IAGetPrimitiveTopology(&prev_topology);

      call.context->OMSetRenderTargets(1, &mv_rtv, nullptr);
      call.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      Game::BindLumaShader(call.context, COPY_VS_HASH);
      Game::BindLumaShader(call.context, DECODE_MVS_HASH);
      call.context->Draw(4, 0);

      ID3D11RenderTargetView* restore_rtv = prev_rtv.Get();
      call.context->OMSetRenderTargets(1, &restore_rtv, prev_dsv.Get());
      call.context->VSSetShader(prev_vs.Get(), nullptr, 0);
      call.context->PSSetShader(prev_ps.Get(), nullptr, 0);
      call.context->IASetPrimitiveTopology(prev_topology);
   }

   if (Game::Effects::SR::Draw(call, overrides))
   {
      if (const GameDeviceData* data = call.device_data->game; data && overrides.dynamic_resolution.value_or(false) && data->found_per_view_globals)
         Game::Resources::Scaling::Begin(call.device);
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

// Call 1 draws the scene into "fg_hudless" (Luma_FF7R_PostProcess_Scene_<hash>). Call 2 is the game's: its shader reads it and adds
// only the UI (LumaData.GameData.HudlessDrawn). Core composes "fg_hudless" for FG at the present.
Game::DrawResult OnDrawOutputPass(const Game::D3D11::Call& call, bool is_hdr)
{
   if (!::BeginOutputPass(call.device_data, is_hdr) || !call.device || !call.draw)
      return Game::DrawResult::None;
   const uint64_t scene_shader = GetHudlessSceneShader(call.hashes);
   GameDeviceData* const data = call.device_data->game;
   if (!scene_shader || !data || !Game::HasLumaShader(call.device, scene_shader) || !Game::HasLumaShader(call.device, COPY_VS_HASH))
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
   if (!Game::EnsureTexture(call.device, Game::Resources::Database::Fg::HUDLESS, output_desc.Width, output_desc.Height, rtv_desc.Format,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE))
      return Game::DrawResult::None;
   ID3D11RenderTargetView* const hudless_rtv = Game::GetRTV(call.device, Game::Resources::Database::Fg::HUDLESS);
   ID3D11ShaderResourceView* const hudless_srv = Game::GetSRV(call.device, Game::Resources::Database::Fg::HUDLESS);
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
      Game::BindLumaShader(call.context, COPY_VS_HASH);
      Game::BindLumaShader(call.context, scene_shader);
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
   Game::RunOriginal(call);
   srv = prev_srv.Get();
   call.context->PSSetShaderResources(HUDLESS_SLOT, 1, &srv);
   Game::Effects::FG::MarkHudlessDrawn();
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
Game::DrawResult OnDrawTaa(const Game::D3D12::Call& call)
{
   if (!call.device || !call.device_data || call.device_data->HasPass(PassMarker::MainPostProcessing))
      return Game::DrawResult::None;
   call.device_data->MarkPass(PassMarker::Taa);

   // Read UE4 CBPerViewGlobal (b1, 4096 bytes) synchronously from the mapped upload heap
   std::array<std::byte, CB_PER_VIEW_GLOBAL_SIZE> cb1_bytes = {};
   if (Game::ReadBoundCBuffer(call, ShaderStage::Pixel, 1, cb1_bytes))
      ParsePerViewGlobal(*call.device_data, cb1_bytes);

   ID3D12Resource* const output_res = Game::TagBoundRTV(call, 0, Game::Resources::Database::Sr::OUTPUT);
   ID3D12Resource* const depth_res = Game::TagBoundSRV(call, ShaderStage::Pixel, 1, Game::Resources::Database::Scene::DEPTH);
   ID3D12Resource* const color_res = Game::TagBoundSRV(call, ShaderStage::Pixel, 2, Game::Resources::Database::Sr::COLOR);
   if (!output_res || !depth_res || !color_res)
      return Game::DrawResult::None;

   const D3D12_RESOURCE_DESC out_desc = output_res->GetDesc();
   const uint2 upscaled_size = {uint32_t(out_desc.Width), out_desc.Height};
   const std::optional<D3D12_VIEWPORT> viewport = Game::GetViewport(call.list);
   const uint2 render_size = viewport && viewport->Width > 0.f && viewport->Height > 0.f
      ? uint2{uint32_t(viewport->Width + 0.5f), uint32_t(viewport->Height + 0.5f)}
      : call.device_data->GetResolutions().render;
   const Game::Effects::SR::DrawOverrides overrides = PrepareTaaSr(*call.device_data, render_size, upscaled_size);
   if (!Game::Effects::SR::IsActive() && !Game::Effects::FG::ShouldGenerate())
      return Game::DrawResult::None;

   if (!Game::EnsureTexture(call.device, Game::Resources::Database::Scene::MOTION_VECTORS, upscaled_size.x, upscaled_size.y, DXGI_FORMAT_R16G16_FLOAT,
          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
      return Game::DrawResult::None;

   if (!Game::DrawFullscreenToEntry(call, COPY_VS_HASH, DECODE_MVS_HASH, Game::Resources::Database::Scene::MOTION_VECTORS, DXGI_FORMAT_R16G16_FLOAT,
          upscaled_size))
      return Game::DrawResult::None;

   if (Game::Effects::SR::Draw(call, overrides))
   {
      if (const GameDeviceData* data = call.device_data->game; data && overrides.dynamic_resolution.value_or(false) && data->found_per_view_globals)
         Game::Resources::Scaling::Begin(call.device);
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

   // The game's target: its size and format (a typeless one gets no render target view: no split)
   ID3D12Resource* const output_res = Game::TagBoundRTV(call, 0, OUTPUT_TARGET);
   if (!output_res)
      return Game::DrawResult::None;
   const D3D12_RESOURCE_DESC output_desc = output_res->GetDesc();
   const uint2 output_size = {uint32_t(output_desc.Width), output_desc.Height};
   if (output_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || output_desc.SampleDesc.Count != 1)
      return Game::DrawResult::None;
   if (!Game::EnsureTexture(call.device, Game::Resources::Database::Fg::HUDLESS, output_size.x, output_size.y, output_desc.Format,
          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
      return Game::DrawResult::None;

   data->hudless_drawn = true;
   if (!Game::DrawFullscreenToEntry(call, COPY_VS_HASH, scene_shader, Game::Resources::Database::Fg::HUDLESS, output_desc.Format, output_size))
   {
      data->hudless_drawn = false;
      return Game::DrawResult::None;
   }
   Game::Effects::FG::MarkHudlessDrawn();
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

void OnInitSwapchain(IDXGISwapChain*, ID3D12CommandQueue* queue, bool)
{
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
      ::OnInitSwapchain(device.Get());
}

void OnPresent(IDXGISwapChain*, ID3D12CommandQueue* queue)
{
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))))
      ::OnPresent(device.Get());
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
   return Game::Effects::SR::IsActive();
}

// Why a setting can't be changed now (Settings::Compatibility)
const std::array RULES = {
   Settings::Compatibility::Rule{.id = "ff7r.sharpness-resolution",
      .setting = "FXRCAS",
      .check = []() -> std::optional<std::string> {
         if (can_sharpen_atomic.load(std::memory_order_relaxed))
            return std::nullopt;
         return "Sharpening runs only when the game renders at the output resolution";
      }},
   Settings::Compatibility::Rule{.id = "ff7r.tonemap-hdr",
      .setting = "TonemapType",
      .check = []() -> std::optional<std::string> {
         if (IsHdrMode())
            return std::nullopt;
         return "HDR only";
      }},
};

constexpr std::array<std::string_view, 2> TONEMAP_TYPES = {"Vanilla", "Neutwo"};
#if DEVELOPMENT
constexpr std::array<std::string_view, 4> PRELOAD_REACH_MODES = {"Whole Area", "Ring 1", "Rings 1-2", "Next Zone (Directional)"};
#endif

const std::array SETTINGS = {
   Setting{
      .key = "FXBloom",
      .label = "Bloom",
      .tooltip = "Bloom strength multiplier. Default is 50.",
      .category = "Post Processing",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_bloom, [](float value) { return value * 0.02f; }},
   },
   Setting{
      .key = "FXVignette",
      .label = "Vignette",
      .tooltip = "Vignette strength multiplier. Default is 50.",
      .category = "Post Processing",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_vignette, [](float value) { return value * 0.02f; }},
   },
   Setting{
      .key = "FXFilmGrain",
      .label = "Film Grain",
      .tooltip = "Film grain strength multiplier. 0 is the vanilla look.",
      .category = "Post Processing",
      .default_value = 0.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_film_grain_strength, [](float value) { return value * 0.02f; }},
   },
   Setting{
      .key = "FXRCAS",
      .label = "Sharpness",
      .tooltip = "RCAS sharpening strength multiplier. 0 is the vanilla look.",
      .category = "Post Processing",
      .default_value = 33.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_sharpness_strength, [](float value) { return value * 0.01f; }},
      .is_visible = &IsRcasVisible,
   },
   Setting{
      .key = "FXHDRVideos",
      .label = "HDR Videos",
      .tooltip = "Enable or disable HDR video playback. Default is On.",
      .category = "Post Processing",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_hdr_videos},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "TonemapType",
      .label = "Tone Map Type",
      .tooltip = "Tone mapping algorithm to use",
      .category = "Color Grading",
      .default_value = EnumIndex{1},
      .enum_labels = TONEMAP_TYPES,
      .source = Binding{&cb_luma_global_settings.GameSettings.tonemap_type},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "CustomLUTStrength",
      .label = "LUT Strength",
      .tooltip = "LUT strength multiplier.",
      .category = "Color Grading",
      .default_value = 100.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.custom_lut_strength, [](float value) { return value * 0.01f; }},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeHueCorrection",
      .label = "Hue Shift",
      .category = "Color Grading",
      .default_value = 0.3f,
      .range = Range{0.f, 1.f},
      .format = "%.2f",
      .source = Binding{&cb_luma_global_settings.GameSettings.hue_correction_strength},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeExposure",
      .label = "Exposure",
      .category = "Color Grading",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .format = "%.2f",
      .source = Binding{&cb_luma_global_settings.GameSettings.exposure},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeHighlights",
      .label = "Highlights",
      .category = "Color Grading",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.highlights, [](float value) { return value * 0.02f; }},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeShadows",
      .label = "Shadows",
      .category = "Color Grading",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.shadows, [](float value) { return value * 0.02f; }},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeContrast",
      .label = "Contrast",
      .category = "Color Grading",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.contrast, [](float value) { return value * 0.02f; }},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeSaturation",
      .label = "Saturation",
      .category = "Color Grading",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.saturation, [](float value) { return value * 0.02f; }},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeHighlightSaturation",
      .label = "Highlight Saturation",
      .category = "Color Grading",
      .default_value = 50.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.highlight_saturation, [](float value) { return value * 0.02f; }},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeBlowout",
      .label = "Blowout",
      .category = "Color Grading",
      .default_value = 20.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.blowout, [](float value) { return value * 0.02f; }},
      .is_visible = &IsHdrMode,
   },
   Setting{
      .key = "ColorGradeFlare",
      .label = "Flare",
      .category = "Color Grading",
      .default_value = 0.f,
      .range = Range{0.f, 100.f},
      .format = "%.0f",
      .source = Binding{&cb_luma_global_settings.GameSettings.flare, [](float value) { return value * 0.02f; }},
      .is_visible = &IsHdrMode,
   },
#if DEVELOPMENT
   Setting{
      .key = "NeighbourPreload",
      .label = "Neighbour Zone Preloading",
      .tooltip = "Loads the zones beyond the ones the game already keeps around you, their State levels, and the NPCs the current story step can spawn, in the background and hidden, using the game's own zone adjacency. How far it reaches is decided once per area from the RAM available: the whole area when it fits, fewer zones otherwise, nothing when RAM is short. Removes traversal hitches.",
      .category = "Performance",
      .visibility = Settings::Visibility::Test,
      .default_value = false,
      .source = Settings::Sources::Value{},
   },
   Setting{
      .key = "PreloadReach",
      .label = "Preload Reach",
      .tooltip = "Diagnostic: cap neighbour preloading to Ring 1 or Rings 1-2 instead of the whole area, to compare RAM usage and traversal hitches.",
      .category = "Performance",
      .visibility = Settings::Visibility::Test,
      .default_value = EnumIndex{3},
      .enum_labels = PRELOAD_REACH_MODES,
      .source = Settings::Sources::Value{},
   },
   Setting{
      .key = "PaceLevelVisibility",
      .label = "Pace Level Visibility",
      .tooltip = "Shows and hides streamed levels within one shared time budget per frame (the game's own streaming time limits) instead of letting each level take the whole limit. Spreads the work of a zone change over several frames.",
      .category = "Performance",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .source = Settings::Sources::Value{},
   },
   Setting{
      .key = "SkipContendedPageTrim",
      .label = "Skip Contended Upload Page Release",
      .tooltip = "Experimental: at the end of a frame the DX12 renderer releases one spare upload page, waiting on a lock that streaming threads hold while creating new pages (tens of ms). Skip the release for that frame instead of waiting.",
      .category = "Performance",
      .visibility = Settings::Visibility::Test,
      .default_value = false,
      .source = Settings::Sources::Value{},
   },
#else
   Setting{
      .key = "PreloadArea",
      .label = "Preload Area",
      .tooltip = "Preloads the current area during loading screens to eliminate traversal stutter. Uses more system RAM (automatically RAM-guarded). Off uses resource pooling and visibility pacing only.",
      .category = "Performance",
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
} // namespace

void Luma::Game::Init()
{
   SetInfo({
      .version = "2.0.0",
      .description = DESCRIPTION,
      .credits = CREDITS,
      .links = LINKS,
   });

   Shaders::SetDebugName("TAA", SHADER_HASHES_TAA);
   Shaders::SetDebugName("Title", SHADER_HASHES_TITLE);
   Shaders::SetDebugName("DoF", SHADER_HASHES_DOF);
   Shaders::SetDebugName("Motion Blur", SHADER_HASHES_MOTION_BLUR);
   Shaders::SetDebugName("Downsample Bloom", SHADER_HASHES_DOWNSAMPLE_BLOOM);
   Shaders::SetDebugName("Downsample Bloom", SHADER_HASHES_DOWNSAMPLE_BLOOM_2);
   Shaders::SetDebugName("Upscale Bloom", SHADER_HASHES_UPSCALE_BLOOM);
   Shaders::SetDebugName("Blur Bloom", SHADER_HASHES_BLUR_BLOOM);
   Shaders::SetDebugName("Apply Bloom", SHADER_HASHES_BLOOM);
   Shaders::SetDebugName("Slowdown Menu", SHADER_HASHES_MENU_SLOWDOWN);
   Shaders::SetDebugName("Upscale and Tonemap", SHADER_HASHES_TONEMAP);
   Shaders::SetDebugName("Velocity Flatten", SHADER_HASHES_VELOCITY_FLATTEN);
   Shaders::SetDebugName("Velocity Gather", SHADER_HASHES_VELOCITY_GATHER);
   Shaders::SetDebugName("Ambient Occlusion", SHADER_HASHES_AMBIENT_OCCLUSION);
   Shaders::SetDebugName("Ambient Occlusion Temporal (SSAO algorithm)", SHADER_HASHES_SSAO_TEMPORAL);
   Shaders::SetDebugName("Ambient Occlusion Denoise 1", SHADER_HASHES_AMBIENT_OCCLUSION_DENOISE_1);
   Shaders::SetDebugName("Ambient Occlusion Denoise 2", SHADER_HASHES_AMBIENT_OCCLUSION_DENOISE_2);
   Shaders::SetDebugName("Output HDR", SHADER_HASHES_OUTPUT_HDR);
   Shaders::SetDebugName("Output SDR", SHADER_HASHES_OUTPUT_SDR);
   Shaders::RedirectHashes("PostProcess_Final", SHADER_HASHES_OUTPUT);
   Resources::Database::RegisterRuntimeTexture("ff7r_output_target");

   Shaders::AddDefine({
      .name = "SSAO_ALGORITHM",
      .label = "SSAO Algorithm",
      .tooltip = "AO algorithm\n0 - Original game SSAO\n1 - VBAO",
      .default_value = 1,
      .range = Range{0, 1},
   });
   Engine::UE::EnableResolutionControls();
   Settings::Register(SETTINGS);
   Settings::AddChangeListener(&OnGameSettingChanged);
   Settings::Compatibility::Register(RULES);
   Settings::SetDefault(Settings::Core::PAPER_WHITE, 250.f);
   Settings::SetDefault(Settings::Core::UI_PAPER_WHITE, 250.f);
   Settings::SetDefault(Settings::Core::LINK_OS_WHITE_LEVEL, false);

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
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror,
         .hdr_output = Display::Swapchain::OutputMode::Hdr10,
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
   Resources::SetUpgrades({
      .formats = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R11G11B10_FLOAT},
      .size_filters = Resources::Upgrade::SizeFilters::SwapchainResolution | Resources::Upgrade::SizeFilters::SwapchainAspectRatio |
         Resources::Upgrade::SizeFilters::CustomAspectRatio,
      .custom_aspect_ratios = {16.f / 9.f},
      .lut = {.size = 32, .dimensions = Resources::Upgrade::LutDimensions::_3D},
   });
   SetEvents(D3D11::Events{
      .on_init_swapchain = &D3D11Events::OnInitSwapchain,
      .on_present = &D3D11Events::OnPresent,
      .on_map = &D3D11Events::OnMap,
      .on_unmap = &D3D11Events::OnUnmap,
      .on_update_subresource = &D3D11Events::OnUpdateSubresource,
   });
   SetEvents(D3D12::Events{
      .on_init_swapchain = &D3D12Events::OnInitSwapchain,
      .on_present = &D3D12Events::OnPresent,
   });
   OnShaderDraw(SHADER_HASHES_TAA, &D3D11Events::OnDrawTaa);
   OnShaderDraw(SHADER_HASHES_DOF, &D3D11Events::OnDrawDofAndMotionBlur);
   OnShaderDraw(SHADER_HASHES_MOTION_BLUR, &D3D11Events::OnDrawDofAndMotionBlur);
   OnShaderDraw(SHADER_HASHES_OUTPUT_HDR, &D3D11Events::OnDrawOutputHdr);
   OnShaderDraw(SHADER_HASHES_OUTPUT_SDR, &D3D11Events::OnDrawOutputSdr);
   OnShaderDraw(SHADER_HASHES_TAA, &D3D12Events::OnDrawTaa);
   OnShaderDraw(SHADER_HASHES_OUTPUT_HDR, &D3D12Events::OnDrawOutputHdr);
   OnShaderDraw(SHADER_HASHES_OUTPUT_SDR, &D3D12Events::OnDrawOutputSdr);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
