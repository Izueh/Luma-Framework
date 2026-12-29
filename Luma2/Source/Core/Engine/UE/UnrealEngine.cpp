#include "Engine/UE/UnrealEngine.hpp"

#include "Display/DisplayMode.hpp"
#include "Effects/SuperResolution/SuperResolution.hpp"
#include "Engine/UE/ConsoleEditor.hpp"
#include "Engine/UE/ConsoleManager.hpp"
#include "Engine/UE/DiaphragmDof.hpp"
#include "Engine/UE/EngineVersion.hpp"
#include "Engine/UE/GameSpeedHook.hpp"
#include "Engine/UE/HighDPI.hpp"
#include "Engine/UE/Patching.hpp"
#include "Engine/UE3/ObjectVelocity.hpp"
#include "Engine/UE3/Resolution.hpp"
#include "Engine/UE3/SceneMotion.hpp"
#include "Game/GameRegistry.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderDefines.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "System/Paths.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "UI/UI.hpp"
#include "Utils/Strings.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {
namespace {

// Constants
constexpr std::string_view HDR_TABLE[] = {"Luma", "Engine", "Unreal", "HDR"};
constexpr Settings::Id<bool> USE_LEGACY_HDR{"Luma.Engine.Unreal.HDR.UseLegacyHDR"};
constexpr Settings::Id<bool> LEGACY_UE3_HDR{"Luma.Engine.Unreal.HDR.UE3HDR"};
constexpr Settings::Id<float> HUE{"Luma.Engine.Unreal.HDR.HighlightsHuePreservation"};
constexpr Settings::Id<float> CHROMA{"Luma.Engine.Unreal.HDR.HighlightsChrominancePreservation"};
constexpr Settings::Id<float> SATURATION{"Luma.Engine.Unreal.HDR.Chrominance"};
constexpr Settings::Id<float> SOFTEN{"Luma.Engine.Unreal.HDR.HighlightsSoftening"};
constexpr Settings::Id<float> BLACK{"Luma.Engine.Unreal.HDR.RaisedBlacksReduction"};
constexpr std::string_view DEFINE_ENABLE_HIGHLIGHTS_SOFTENING = "Defines.ENABLE_HIGHLIGHTS_SOFTENING";

// State
bool g_configured = false;
Options g_base_options;
std::once_flag g_resolve_once;
std::once_flag g_init_once;
std::atomic<bool> g_initialized = false;
ResolvedConfig g_resolved;
std::atomic<bool> g_ue3_post_process = false;
bool g_high_dpi_patched = false;
float g_default_hue = 0.4f;
float g_default_chroma = 0.2f;
bool g_swapping_hdr_defaults = false;
uint16_t g_post_process_version = 0;
std::mutex g_sm51_dump_mutex;
std::unordered_set<uint32_t> g_sm51_dumped_hashes;
std::atomic<bool> g_sm51_notified = false;

static_assert(offsetof(CB::LumaGlobalSettings, FrameIndex) == 3 * 16 + 4);
static_assert(offsetof(CB::LumaInstanceData, PositionScale) == 2 * 16 + 2 * 4); // UE_PositionScale.recipe.yml

// Helpers
bool CanUseLegacyHDR()
{
   if (!Display::DisplayMode::IsHdr())
      return false;
   const uint32_t version = g_post_process_version ? g_post_process_version : GetStaticVersion().Value();
   return version == 0 || version >= 408;
}

void SyncLegacyHDRDefaults(bool use_legacy_hdr, bool swap_current)
{
   if (g_swapping_hdr_defaults)
      return;
   g_swapping_hdr_defaults = true;
   const bool had_default_hdr_parameters =
      std::abs(Settings::Get(HUE) - g_default_hue) < 1e-4f &&
      std::abs(Settings::Get(CHROMA) - g_default_chroma) < 1e-4f;
   g_default_hue = use_legacy_hdr ? 0.667f : 0.4f;
   g_default_chroma = use_legacy_hdr ? 0.333f : 0.2f;
   Settings::SetDefault(HUE, g_default_hue);
   Settings::SetDefault(CHROMA, g_default_chroma);
   if (swap_current && had_default_hdr_parameters)
   {
      Settings::Set(HUE, g_default_hue);
      Settings::Set(CHROMA, g_default_chroma);
   }
   g_swapping_hdr_defaults = false;
}

void OnHDRSettingChanged(const Settings::Setting& setting, const Settings::Value& value)
{
   if (setting.key == USE_LEGACY_HDR.key)
   {
      const bool use_legacy_hdr = std::get<bool>(value);
      CombineLUT::SetUseLegacyHDR(use_legacy_hdr);
      SyncLegacyHDRDefaults(use_legacy_hdr, true);
      return;
   }
   if (setting.section == Settings::Section::Display || setting.key.starts_with("Luma.Engine.Unreal.HDR."))
      CombineLUT::RequestRebuild();
}

void RegisterHDRSettings()
{
   using namespace Settings;
   using Sources::Binding;

   Shaders::Defines::Add({
      .name = "ENABLE_LUMA",
      .label = "Enable Luma HDR Look",
      .tooltip = "Non Legacy HDR only: Allow disabling the mod's improvements to the game's look",
      .default_value = 1,
      .range = Range{0, 1},
   });
   Shaders::Defines::Add({
      .name = "LEGACY_HDR_TONEMAP_TYPE",
      .label = "Legacy HDR Tonemap Type",
      .tooltip = "Legacy UE4+ HDR only:\n0 - Vanilla SDR\n1 - Pumbo AdvancedAutoHDR\n2 - Luma HDR (Vanilla+) (Suggested)\n3 - Raw/Untonemapped",
      .default_value = 2,
      .range = Range{0, 3},
   });
   Shaders::Defines::Add({
      .name = "ENABLE_HIGHLIGHTS_SOFTENING",
      .label = "Enable Highlights Softening",
      .tooltip = "Fixes visible steps around strong lights that burn through bloom. It will soften the scene highlights before adding bloom to smooth it all (e.g. light bulbs, neons, particles).\n"
                 "This problem never appeared in SDR as it'd clip before you could see it.\n"
                 "On UE 4.8+, changing this requires a restart.",
      .default_value = 1,
      .range = Range{0, 1},
   });

   auto& cb = Resources::LumaCBuffers::cb_luma_global_settings.UE;
   static const std::array HDR_SETTINGS = {
      WithSchema(USE_LEGACY_HDR, {HDR_TABLE, "UseLegacyHDR"}, false, Setting{
                                                                        .label = "Use Legacy HDR",
                                                                        .tooltip = "Fallback on the old method of adding HDR.",
                                                                        .section = Section::UnrealEngine,
                                                                        .category = "Unreal Engine - HDR",
                                                                        .live = true,
                                                                        .is_visible = &CanUseLegacyHDR,
                                                                     }),
      WithSchema(LEGACY_UE3_HDR, {HDR_TABLE, "UE3HDR"}, true, Setting{
                                                                 .label = "UE3 HDR",
                                                                 .section = Section::UnrealEngine,
                                                                 .category = "Unreal Engine - HDR",
                                                                 .live = true,
                                                                 .is_visible = [] { return g_base_options.ue3_mode || GetStaticVersion().IsUE3(); },
                                                              }),
      WithSchema(HUE, {HDR_TABLE, "HighlightsHuePreservation"}, 0.4f, Setting{
                                                                         .label = "Highlights hue preservation",
                                                                         .tooltip = "The higher the value, the more we preserve the original (SDR) highlights hue (ELI5: color), which depending on the game, might often be distorted for HDR.",
                                                                         .section = Section::UnrealEngine,
                                                                         .category = "Unreal Engine - HDR",
                                                                         .range = Range{0.f, 1.f},
                                                                         .source = Binding{&cb.HDRHighlightsHuePreservation},
                                                                         .live = true,
                                                                      }),
      WithSchema(CHROMA, {HDR_TABLE, "HighlightsChrominancePreservation"}, 0.2f, Setting{
                                                                                    .label = "Highlights chrominance preservation",
                                                                                    .tooltip = "The higher the value, the more we preserve the original (SDR) highlights chrominance (ELI5: saturation), which depending on the game, might often be overly desaturated for HDR.",
                                                                                    .section = Section::UnrealEngine,
                                                                                    .category = "Unreal Engine - HDR",
                                                                                    .range = Range{0.f, 1.f},
                                                                                    .source = Binding{&cb.HDRHighlightsChrominancePreservation},
                                                                                    .live = true,
                                                                                 }),
      WithSchema(SATURATION, {HDR_TABLE, "Chrominance"}, 1.f, Setting{
                                                                 .label = "Saturation",
                                                                 .tooltip = "Controls the global saturation/chrominance.",
                                                                 .section = Section::UnrealEngine,
                                                                 .category = "Unreal Engine - HDR",
                                                                 .range = Range{0.f, 2.f},
                                                                 .source = Binding{&cb.HDRChrominance},
                                                                 .live = true,
                                                              }),
      WithSchema(SOFTEN, {HDR_TABLE, "HighlightsSoftening"}, 1.f, Setting{
                                                                     .label = "Highlights softening",
                                                                     .tooltip = "Softens the highlights without affecting the peak brightness.",
                                                                     .section = Section::UnrealEngine,
                                                                     .category = "Unreal Engine - HDR",
                                                                     .range = Range{0.f, 10.f},
                                                                     .source = Binding{&cb.HDRHighlightsSoftening},
                                                                     .live = true,
                                                                  }),
      WithSchema(BLACK, {HDR_TABLE, "RaisedBlacksReduction"}, 0.5f, Setting{
                                                                       .label = "Raised blacks reduction",
                                                                       .tooltip = "Remaps raised or crushed blacks in more modern ways, without losing the color tint.",
                                                                       .section = Section::UnrealEngine,
                                                                       .category = "Unreal Engine - HDR",
                                                                       .range = Range{0.f, 1.f},
                                                                       .source = Binding{&cb.RaisedBlacksReduction},
                                                                       .live = true,
                                                                    }),
   };
   Settings::Register(HDR_SETTINGS, Kind::Luma);
   Settings::AddChangeListener(&OnHDRSettingChanged);
   for (auto id : {HUE, CHROMA})
   {
      const Settings::Compatibility::Rule rule{.id = id.key, .setting = id.key, .check = []() -> std::optional<std::string> {
                                                  if (!Display::DisplayMode::IsHdr())
                                                     return "Requires HDR";
                                                  if (CombineLUT::IsUsingLegacyHDR() && Settings::Get<int32_t>("Defines.LEGACY_HDR_TONEMAP_TYPE") != 2)
                                                     return "Requires Luma HDR (Vanilla+) tonemap type";
                                                  return {};
                                               }};
      Settings::Compatibility::Register({&rule, 1});
   }
   for (auto id : {SATURATION, SOFTEN})
   {
      const Settings::Compatibility::Rule rule{.id = id.key, .setting = id.key, .check = []() -> std::optional<std::string> {
                                                  if (!Display::DisplayMode::IsHdr())
                                                     return "Requires HDR";
                                                  return {};
                                               }};
      Settings::Compatibility::Register({&rule, 1});
   }
}

bool IsUE3(const Options& options, const Tonemap::Options& tonemap)
{
   if (options.ue3_mode)
      return true;
   return options.tonemap ? tonemap.lut.version == 300 : GetStaticVersion().IsUE3();
}

bool IsUE4OrLater(const Options& options, const Tonemap::Options& tonemap)
{
   if (options.ue3_mode)
      return false;
   return options.tonemap ? tonemap.lut.version >= 400 : !GetStaticVersion().IsUE3();
}

void DumpSkippedSM51Shader(uint32_t hash, std::span<const uint8_t> container)
{
   {
      std::scoped_lock lock(g_sm51_dump_mutex);
      if (!g_sm51_dumped_hashes.insert(hash).second)
         return;
   }
   const std::string target = Shaders::Container::GetTarget(container);
   const std::filesystem::path directory = System::Paths::GetShaderDump();
   std::error_code error;
   std::filesystem::create_directories(directory, error);
   const std::filesystem::path path = directory / std::format(L"0x{:08X}{}{}.cso", hash, target.empty() ? L"" : L".", std::wstring(target.begin(), target.end()));
   std::ofstream stream(path, std::ios::binary | std::ios::trunc);
   stream.write(reinterpret_cast<const char*>(container.data()), std::streamsize(container.size()));
   if (stream)
      Log::Warning("UE: skipping SM5.1 {} shader 0x{:08X} (only SM5.0 is supported on D3D12); dumped to {}", target, hash, Utils::Strings::ToUtf8(path));
   else
      Log::Warning("UE: skipping SM5.1 {} shader 0x{:08X} (only SM5.0 is supported on D3D12); dump to {} failed", target, hash, Utils::Strings::ToUtf8(path));
   if (!g_sm51_notified.exchange(true, std::memory_order_relaxed))
      Notifications::Post(Notifications::Kind::Warning, "Unreal Engine D3D12: skipped SM5.1 shader(s); only SM5.0 is supported. Dumped to Luma/Shaders/Dump.");
}

std::vector<Trace::PropertyEntry> CollectStatus()
{
   if (!g_initialized.load(std::memory_order_acquire))
      return {{"EngineVersion", "", "Waiting for the first device", ""}};
   const auto& [options, tonemap] = GetResolvedConfig();
   const Version version = GetVersion();
   const bool ue3 = g_ue3_post_process.load(std::memory_order_relaxed) || options.ue3_mode || GetStaticVersion().IsUE3();
   std::vector<Trace::PropertyEntry> entries = {
      {"EngineVersion", "", version.ToString(), version.IsValid() ? "ok" : "warning"},
   };
   if (!ue3)
   {
      const bool has_console = Console::GetManager() != nullptr;
      entries.push_back({"ConsoleManager", "", has_console ? "Found" : "NotFound", has_console ? "ok" : "warning"});
   }
   const auto add = [&entries](bool enabled, const char* name, auto get_status) {
      if (enabled)
         entries.push_back({name, "", std::string(get_status()), ""});
   };
   add(options.high_dpi && !ue3, "HighDPI", &HighDPI::GetStatus);
   add(options.tonemap && ue3, "UE3HDR", &UE3::HDR::GetStatus);
   add(options.tonemap && !ue3, "CombineLUT", &CombineLUT::GetStatus);
   add(options.tonemap && !ue3, "Tonemap", &Tonemap::GetStatus);
   add(options.super_resolution && !ue3, "ViewBuffer", &ViewBuffer::GetStatus);
   add(options.super_resolution && !ue3, "SuperResolution", &SuperResolution::GetStatus);
   add(options.game_speed_hook && !ue3, "GameSpeedHook", &GameSpeedHook::GetStatus);
   add(options.resolution && !ue3, "Resolution", &GetResolutionStatus);
   add(options.resolution && !ue3, "ConsoleTweaks", &GetConsoleTweaksStatus);
   add(options.resolution && !ue3, "DiaphragmDOF", &DiaphragmDof::GetStatus);
   add(options.camera_hook, "CameraHook", &CameraHook::GetStatus);
   return entries;
}

void OnDrawAbout(DeviceData&)
{
   // Required by the Unreal Engine EULA, for the shaders modified from Unreal Engine source code
   static const std::string NOTICE = std::format(
      "Luma for \"{}\" uses Unreal\xC2\xAE Engine. Unreal\xC2\xAE is a trademark or registered trademark of Epic Games, Inc. in the United States of America and elsewhere.\n"
      "Unreal\xC2\xAE Engine, Copyright 1998 - {}, Epic Games, Inc. All rights reserved.",
      Game::Registry::GetInfo().name, __DATE__ + 7);
   UI::Widgets::Paragraph(NOTICE);
}

void OnDrawDevelopment(DeviceData&)
{
   Console::DrawEditor();
}

void Initialize()
{
   const auto start = std::chrono::steady_clock::now();
   const auto& [options, tonemap] = GetResolvedConfig();
   const bool ue3 = IsUE3(options, tonemap);
   const bool modern = IsUE4OrLater(options, tonemap);
   if (!ue3)
      Console::Initialize();
   if (options.tonemap && !options.ue3_mode && tonemap.lut.enabled && tonemap.lut.version >= 400)
      CombineLUT::Initialize(g_resolved.tonemap.lut);
   if (options.high_dpi && modern)
      g_high_dpi_patched = HighDPI::Prepare(GetVersion().Value());
   if (options.super_resolution && modern)
      ViewBuffer::Install();
   if (options.resolution && modern)
   {
      DiaphragmDof::Install();
      InitializeDynamicResolution();
   }
#ifndef _WIN64
   if (options.ue3_renderer_hooks && options.ue3_overrides && !UE3::UE3RendererHooks::Install(*options.ue3_overrides))
      Log::Warning("UE3: renderer code not recognized");
#endif
   if (options.game_speed_hook && modern)
      GameSpeedHook::Update();
   if (options.camera_hook)
      CameraHook::Update(ue3 ? Version{3} : GetVersion(), options.camera_profile);
   const auto elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
   Log::Info("UE: initialized in {:.1f} ms", elapsed_ms);
   g_initialized.store(true, std::memory_order_release);
}

void OnInitDevice(DeviceData& data)
{
   if (!data.ue)
      return;
   std::call_once(g_init_once, &Initialize);
   const auto& [options, tonemap] = GetResolvedConfig();
   const bool ue3 = IsUE3(options, tonemap);
   const bool modern = IsUE4OrLater(options, tonemap);
   g_ue3_post_process.store(ue3, std::memory_order_relaxed);
   if (options.super_resolution && modern)
   {
      data.ue->sr.hooks = options.sr_hooks;
      for (const uint32_t hash : options.known_taa_hashes)
         SuperResolution::TrackKnown(data.ue->sr, hash, options.known_taa_info);
   }
}

#ifndef _WIN64
void BeginUE3Frame(DeviceData& data, const Options& options)
{
   if (!options.ue3_renderer_hooks || !options.ue3_overrides)
      return;
   auto& state = *data.ue;
   if (options.ue3_scene_motion)
   {
      state.ue3_velocity.history.Advance();
      state.ue3_velocity.objects.Reset();
      state.ue3_velocity.scene_depth.Reset();
   }
   const bool active = std::exchange(state.ue3_evaluated, false) && Settings::IsEnabled() && Effects::SR::IsActive();
   data.SetRenderResolution(UE3::UE3RendererHooks::BeginFrame(data.GetResolutions().output, active, UE3::GetTargetScreenPercentage()));
}
#endif

void OnInitSwapchain(DeviceData& data, IDXGISwapChain* swapchain, bool resize)
{
#ifndef _WIN64
   if (data.ue)
   {
      // A resize too: the hooks need the new output size before the next frame
      data.ue->ue3_evaluated = false;
      BeginUE3Frame(data, GetResolvedConfig().options);
   }
#endif
   if (!data.ue || !swapchain || resize || data.ue->swapchain_initialized)
      return;
   data.ue->swapchain_initialized = true;
   const auto& [options, tonemap] = GetResolvedConfig();
   if (!IsUE3(options, tonemap))
   {
      if (options.resolution)
         ApplyResolutionControls();
      DXGI_SWAP_CHAIN_DESC desc{};
      if (options.high_dpi && g_high_dpi_patched && SUCCEEDED(swapchain->GetDesc(&desc)))
         HighDPI::Refresh(desc.OutputWindow);
   }
   if (options.on_first_swapchain)
      options.on_first_swapchain(data, swapchain);
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   if (!data.ue)
      return;
   const auto& [options, tonemap] = GetResolvedConfig();
   auto& state = *data.ue;
#ifndef _WIN64
   BeginUE3Frame(data, options);
#endif
   if (options.tonemap && !options.ue3_mode)
      Tonemap::Present(state.tone);
   if (IsUE4OrLater(options, tonemap))
   {
      if (options.tonemap)
         CombineLUT::OnPresent(tonemap.lut, Settings::IsEnabled());
      // Before the console tweaks, which leave the console variables it owns alone
      if (options.resolution)
         UpdateDynamicResolution(data);
      if (options.super_resolution)
      {
         SuperResolution::Present(state.sr, data);
         ViewBuffer::Present(state.views);
      }
      if (options.resolution)
         UpdateConsoleTweaks(state.tweaks, data.GetResolutions().output, Effects::SR::IsActive(), Settings::IsEnabled());
      if (options.game_speed_hook)
         GameSpeedHook::Update();
   }
   if (options.camera_hook)
      CameraHook::Update(IsUE3(options, tonemap) ? Version{3} : GetVersion(), options.camera_profile);
}

void OnDestroy(DeviceData& data)
{
   if (!data.ue)
      return;
   const auto& [options, tonemap] = GetResolvedConfig();
   if (options.tonemap && !options.ue3_mode)
   {
      if (ID3D12Device* const* const device = std::get_if<ID3D12Device*>(&data.device); device && *device)
         CombineLUT::ReleaseDeviceObjects(*device);
   }
   if (options.resolution && !options.ue3_mode)
      UpdateConsoleTweaks(data.ue->tweaks, {}, false, false);
}

void OnCreateShaderD3D11(ID3D11Device* device, ShaderStage stage, uint32_t hash, std::span<const uint8_t> container, ID3D11DeviceChild* shader)
{
   const auto& [options, tonemap] = GetResolvedConfig();
   if (options.ue3_scene_motion)
      UE3::ObjectVelocity::Classify(device, stage, hash, container, shader);
   if (stage != ShaderStage::Pixel && stage != ShaderStage::Compute)
      return;
   auto* data = Devices::Find(device);
   if (!data || !data->ue)
      return;
   auto code = Shaders::Container::GetProgramCode(container);
   if (code.empty())
      return;
   auto& state = *data->ue;
   if (IsUE3(options, tonemap))
   {
      if (options.tonemap && stage == ShaderStage::Pixel)
         UE3::HDR::Track(state.ue3_hdr, tonemap.lut, hash, code);
      return;
   }
   if (options.super_resolution && options.known_taa_hashes.empty() && IsUE4OrLater(options, tonemap))
      SuperResolution::Track(state.sr, hash, code);
   if (options.tonemap)
   {
      if (tonemap.lut.enabled)
         CombineLUT::Track(state.lut, tonemap.lut, hash, CombineLUT::Detect(tonemap.lut, stage, code));
      Tonemap::Track(state.tone, tonemap, stage, hash, code);
   }
}

void OnCreateShaderD3D12(ID3D12Device* device, ShaderStage stage, uint32_t hash, std::span<const uint8_t> container)
{
   if (stage != ShaderStage::Pixel && stage != ShaderStage::Compute)
      return;
   const auto program = Shaders::Container::GetProgram(container);
   if (!program || program->dxil)
      return;
   if (program->major == 5 && program->minor == 1)
   {
      DumpSkippedSM51Shader(hash, container);
      return;
   }
   if (program->major != 5 || program->minor != 0)
      return;
   auto* data = Devices::Find(device);
   if (!data || !data->ue)
      return;
   const auto& [options, tonemap] = GetResolvedConfig();
   if (!IsUE4OrLater(options, tonemap))
      return;
   auto& state = *data->ue;
   {
      std::scoped_lock lock(state.seen_d3d12_mutex);
      if (!state.seen_d3d12_shaders.insert(hash).second)
         return;
   }
   auto code = Shaders::Container::GetProgramCode(container);
   if (code.empty())
      return;
   if (options.super_resolution && options.known_taa_hashes.empty())
      SuperResolution::Track(state.sr, hash, code);
   if (options.tonemap)
   {
      if (tonemap.lut.enabled)
         CombineLUT::Track(state.lut, tonemap.lut, hash, CombineLUT::Detect(tonemap.lut, stage, code));
      Tonemap::Track(state.tone, tonemap, stage, hash, code);
   }
}

Game::DrawResult OnVariantD3D11(const Game::D3D11::Call& call)
{
   if (call.device_data && call.device_data->ue)
      Tonemap::Gate(call.device_data->ue->tone, call);
   return Game::DrawResult::None;
}

Game::DrawResult OnVariantD3D12(const Game::D3D12::Call& call)
{
   if (call.device_data && call.device_data->ue)
      Tonemap::Gate(call.device_data->ue->tone, call);
   return Game::DrawResult::None;
}

Game::DrawResult OnKnownTaaD3D11(const Game::D3D11::Call& call)
{
   if (!call.device || !call.device_data || !call.device_data->ue || call.device_data->HasPass(PassMarker::MainPostProcessing))
      return Game::DrawResult::None;
   // Even without super resolution, as the game's later passes look for it
   call.device_data->MarkPass(PassMarker::Taa);
   return SuperResolution::DrawPass(call.device_data->ue->sr, call.device_data->ue->views, call);
}

Game::DrawResult OnKnownTaaD3D12(const Game::D3D12::Call& call)
{
   if (!call.device || !call.device_data || !call.device_data->ue || call.device_data->HasPass(PassMarker::MainPostProcessing))
      return Game::DrawResult::None;
   // Even without super resolution, as the game's later passes look for it
   call.device_data->MarkPass(PassMarker::Taa);
   return SuperResolution::DrawPass(call.device_data->ue->sr, call.device_data->ue->views, call);
}

Game::DrawResult OnCallD3D11(const Game::D3D11::Call& call)
{
   if (!call.device_data || !call.device_data->ue || !Settings::IsEnabled() || !Shaders::Variants::IsLoaded())
      return Game::DrawResult::None;
   auto& state = *call.device_data->ue;
   const auto& [options, tonemap] = GetResolvedConfig();
   if (IsUE3(options, tonemap))
      return options.tonemap && Settings::Get(LEGACY_UE3_HDR)
         ? UE3::HDR::DrawPass(state.ue3_hdr, call)
         : Game::DrawResult::None;
   if (options.super_resolution && options.known_taa_hashes.empty() && IsUE4OrLater(options, tonemap))
   {
      const auto result = SuperResolution::DrawPass(state.sr, state.views, call);
      if (result != Game::DrawResult::None)
         return result;
   }
   if (options.tonemap)
   {
      if (tonemap.lut.enabled)
      {
         const auto result = CombineLUT::CaptureDraw(state.lut, tonemap.lut, call);
         if (result != Game::DrawResult::None)
            return result;
      }
      const auto tonemap_result = Tonemap::DrawPass(state.tone, tonemap.lut.enabled ? &state.lut : nullptr, tonemap, call);
      if (tonemap_result != Game::DrawResult::None || Tonemap::IsTonemapper(state.tone, call.hashes[size_t(ShaderStage::Pixel)]))
         return tonemap_result;
   }
   return options.super_resolution && options.known_taa_hashes.empty() ? SuperResolution::TryBypassUpscale(state.sr, call) : Game::DrawResult::None;
}

Game::DrawResult OnCallD3D12(const Game::D3D12::Call& call)
{
   if (!call.device_data || !call.device_data->ue || !Settings::IsEnabled() || !Shaders::Variants::IsLoaded())
      return Game::DrawResult::None;
   auto& state = *call.device_data->ue;
   const auto& [options, tonemap] = GetResolvedConfig();
   if (!IsUE4OrLater(options, tonemap))
      return Game::DrawResult::None;
   if (options.super_resolution && options.known_taa_hashes.empty())
   {
      const auto result = SuperResolution::DrawPass(state.sr, state.views, call);
      if (result != Game::DrawResult::None)
         return result;
   }
   if (options.tonemap)
   {
      if (tonemap.lut.enabled)
      {
         const auto lut_result = CombineLUT::CaptureDraw(state.lut, tonemap.lut, call);
         if (lut_result != Game::DrawResult::None)
            return lut_result;
      }
      const auto tonemap_result = Tonemap::DrawPass(state.tone, tonemap.lut.enabled ? &state.lut : nullptr, tonemap, call);
      if (tonemap_result != Game::DrawResult::None || Tonemap::IsTonemapper(state.tone, call.hashes[size_t(ShaderStage::Pixel)]))
         return tonemap_result;
   }
   return options.super_resolution && options.known_taa_hashes.empty() ? SuperResolution::TryBypassUpscale(state.sr, call) : Game::DrawResult::None;
}

std::optional<Shaders::Patching::PatchOutput> PatchShader(Api api, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container)
{
   const auto& [options, tonemap] = GetResolvedConfig();
   if (options.ue3_mode)
      return std::nullopt;
   return Patching::PatchForApi(tonemap, api, stage, hash, code, container);
}
} // namespace

void Configure(const Options& options)
{
   g_base_options = options;
   g_configured = true;
}

bool IsConfigured()
{
   return g_configured;
}

void Install()
{
   if (!g_configured)
      return;
   const Options& options = g_base_options;
   const bool modern = !options.ue3_mode && !GetStaticVersion().IsUE3();

   if (options.ue3_mode)
      UE3::EnableResolutionControls();
   // The overlay shows the settings in this order: Resolution, HDR, then the rest
   if (options.resolution && modern)
      EnableResolutionControls(options.resolution_config);
   if (options.tonemap)
      RegisterHDRSettings();
   if (options.tonemap)
      Tonemap::Register();
   if (options.super_resolution && modern)
      SuperResolution::Register();
   if (options.camera_hook)
      CameraHook::Register();
   if (options.high_dpi && modern)
      HighDPI::Register();
   if (options.game_speed_hook && modern)
      GameSpeedHook::Register();
   if (options.resolution && modern)
      RegisterConsoleTweaks();
   if (options.ue3_scene_motion)
      UE3::SceneMotion::Register();

   // OR in the binding options the engine requires.
   auto bindings = Resources::Bindings::GetOptions();
   if (!options.ue3_mode || options.tonemap)
   {
      bindings.static_samplers = true;
      bindings.track_cbuffers = true;
      bindings.track_compute = true;
      Resources::Bindings::SetOptions(bindings);
   }
   if (!options.ue3_mode)
   {
      Shaders::Patching::SetEnginePatcher(&PatchShader);
      Shaders::Patching::SetRecipeFilter(SuperResolution::POSITION_SCALE_RECIPE,
         [](ShaderStage stage, std::span<const uint8_t> container) { return SuperResolution::ReadsRenderPosition(GetResolvedConfig().tonemap.lut.version, stage, container); });
   }

   Game::Registry::SetEngineEvents(Game::Events{
      .on_init_device = &OnInitDevice,
      .on_destroy_device = &OnDestroy,
      .on_init_swapchain = &OnInitSwapchain,
      .on_present = &OnPresent,
      .on_draw_about = &OnDrawAbout,
      .on_draw_development = &OnDrawDevelopment,
   });

   const bool known_only = !options.known_taa_hashes.empty() && !options.tonemap && !options.ue3_mode;
   Game::D3D11::Events d3d11{};
   if (options.ue3_scene_motion || options.tonemap || (!options.ue3_mode && options.super_resolution && options.known_taa_hashes.empty()))
      d3d11.on_create_shader = &OnCreateShaderD3D11;
   if (options.super_resolution && modern)
   {
      d3d11.on_init_buffer = &ViewBuffer::OnInitBuffer;
      d3d11.on_map = &ViewBuffer::OnMap;
      d3d11.on_unmap = &ViewBuffer::OnUnmap;
   }
   if (known_only)
      d3d11.on_shader_draw.push_back({std::vector<uint32_t>(options.known_taa_hashes.begin(), options.known_taa_hashes.end()), &OnKnownTaaD3D11});
   else if (!options.ue3_mode)
   {
      if (options.tonemap)
         d3d11.on_variant_draw = &OnVariantD3D11;
      if (options.tonemap || options.super_resolution)
         d3d11.on_draw_or_dispatch = &OnCallD3D11;
   }
   else if (options.tonemap)
      d3d11.on_draw_or_dispatch = &OnCallD3D11;
   Game::Registry::SetEngineEvents(d3d11);

   Game::D3D12::Events d3d12{};
   if (!options.ue3_mode)
   {
      if (options.tonemap || (options.super_resolution && options.known_taa_hashes.empty()))
         d3d12.on_create_shader = &OnCreateShaderD3D12;
      if (known_only)
         d3d12.on_shader_draw.push_back({std::vector<uint32_t>(options.known_taa_hashes.begin(), options.known_taa_hashes.end()), &OnKnownTaaD3D12});
      else
      {
         if (options.tonemap)
            d3d12.on_variant_draw = &OnVariantD3D12;
         if (options.tonemap || options.super_resolution)
            d3d12.on_draw_or_dispatch = &OnCallD3D12;
      }
   }
   Game::Registry::SetEngineEvents(d3d12);

   Trace::RegisterPropertyProvider("Unreal Engine", &CollectStatus);
}

const ResolvedConfig& GetResolvedConfig()
{
   std::call_once(g_resolve_once, [] {
      g_resolved.options = g_base_options;
      if (g_base_options.tonemap)
         g_resolved.tonemap.lut.version = g_base_options.ue3_mode ? uint16_t(300) : uint16_t(GetVersion().Value());
      if (g_base_options.configure_after_load)
         g_base_options.configure_after_load(g_resolved.options, g_resolved.tonemap);
      if (g_resolved.options.tonemap && !g_resolved.options.ue3_mode)
      {
         g_post_process_version = g_resolved.tonemap.lut.version;
         const bool version_known = g_resolved.tonemap.lut.version != 0;
         const bool initial_legacy = !version_known || Settings::Get(USE_LEGACY_HDR);
         if (!version_known)
         {
            Settings::SetDefault(USE_LEGACY_HDR, true);
            Log::Warning("UE: engine version unknown, falling back to UseLegacyHDR=true");
         }
         CombineLUT::SetUseLegacyHDR(initial_legacy);
         if (initial_legacy)
            SyncLegacyHDRDefaults(true, false);
         g_resolved.tonemap.soften = Settings::Get<int32_t>(DEFINE_ENABLE_HIGHLIGHTS_SOFTENING) != 0;
      }
   });
   return g_resolved;
}

void CreateDeviceState(DeviceData& device_data)
{
   if (g_configured && !device_data.ue)
      device_data.ue = new State();
}

void DestroyDeviceState(DeviceData& device_data)
{
   delete device_data.ue;
   device_data.ue = nullptr;
}

void WriteInstanceData(CB::UnrealData& destination, const State& state)
{
   std::scoped_lock lock(state.views.mutex);
   const auto& view = state.views.current;
   if (!view.size.x || !view.size.y)
      return;
   const float x = float(view.size.x);
   const float y = float(view.size.y);
   const float bx = float(view.buffer_size.x ? view.buffer_size.x : view.size.x);
   const float by = float(view.buffer_size.y ? view.buffer_size.y : view.size.y);
   destination.RenderResolution = {x, y, 1.f / x, 1.f / y};
   destination.ViewportRect = {view.view_rect_min.x, view.view_rect_min.y, x, y};
   destination.BufferSizeAndInvSize = {bx, by, 1.f / bx, 1.f / by};
   destination.JitterOffset = view.jitter;
   destination.ClipToPrevClipIndex = view.clip_index;
   std::ranges::copy(view.clip_to_prev, destination.ClipToPrevClip);
}
} // namespace UE
} // namespace Engine
} // namespace Luma
