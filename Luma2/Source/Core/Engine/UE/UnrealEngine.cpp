#include "Engine/UE/UnrealEngine.hpp"

#include "Effects/SuperResolution/SuperResolution.hpp"
#include "Engine/UE/ConsoleEditor.hpp"
#include "Engine/UE/ConsoleManager.hpp"
#include "Engine/UE/DiaphragmDof.hpp"
#include "Engine/UE/EngineVersion.hpp"
#include "Engine/UE/GameSpeedHook.hpp"
#include "Engine/UE/HighDPI.hpp"
#include "Engine/UE3/UE3HDR.hpp"
#include "Settings/Settings.hpp"
#include "Trace/RuntimeStatus.hpp"

#include <atomic>
#include <string>
#include <variant>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {
namespace {

// State
Options g_registered; // For the status, written once on init
std::atomic<bool> g_ue3_post_process = false;

// Helpers
bool IsUE3(const Tonemap::Options* tonemap)
{
   return tonemap ? tonemap->lut.version == 300 : GetStaticVersion().IsUE3();
}

bool IsUE4OrLater(const Tonemap::Options* tonemap)
{
   return tonemap ? tonemap->lut.version >= 400 : !GetStaticVersion().IsUE3();
}

bool PrepareSlate()
{
   static const bool changed = HighDPI::Prepare(GetStaticVersion().Value());
   return changed;
}

std::vector<Trace::PropertyEntry> CollectStatus()
{
   const Options& options = g_registered;
   const Version version = GetVersion();
   const bool has_console = Console::GetManager() != nullptr;
   const bool ue3 = g_ue3_post_process.load(std::memory_order_relaxed) || GetStaticVersion().IsUE3();
   std::vector<Trace::PropertyEntry> entries = {
      {"EngineVersion", "", version.ToString(), version.IsValid() ? "ok" : "warning"},
      {"ConsoleManager", "", has_console ? "Found" : "NotFound", has_console ? "ok" : "warning"},
   };
   const auto add = [&entries](bool enabled, const char* name, auto get_status) {
      if (enabled)
         entries.push_back({name, "", std::string(get_status()), ""});
   };
   add(options.high_dpi, "HighDPI", &HighDPI::GetStatus);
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
} // namespace

void Register(const Options& options)
{
   g_registered = options;
   const bool modern = !GetStaticVersion().IsUE3();
   // The overlay shows the settings in this order: Resolution, HDR, then the rest
   if (options.resolution && modern)
      EnableResolutionControls(options.resolution_config);
   if (options.register_hdr_settings)
      options.register_hdr_settings();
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
   Trace::RegisterPropertyProvider("Unreal Engine", &CollectStatus);
}

void AttachD3D11Events(Game::D3D11::Events& events, const Options& options)
{
   if (!options.super_resolution || GetStaticVersion().IsUE3())
      return;
   events.on_init_buffer = &ViewBuffer::OnInitBuffer;
   events.on_map = &ViewBuffer::OnMap;
   events.on_unmap = &ViewBuffer::OnUnmap;
}

void OnInitDevice(State& state, const Options& options, const Tonemap::Options* tonemap)
{
   g_ue3_post_process.store(IsUE3(tonemap), std::memory_order_relaxed);
   if (options.high_dpi)
      PrepareSlate();
   if (options.super_resolution && IsUE4OrLater(tonemap))
   {
      ViewBuffer::Install();
      state.sr.hooks = options.sr_hooks;
   }
}

void OnInitSwapchain(IDXGISwapChain* swapchain, const Options& options)
{
   if (options.resolution && !GetStaticVersion().IsUE3())
      ApplyResolutionControls();
   DXGI_SWAP_CHAIN_DESC desc{};
   if (options.high_dpi && swapchain && PrepareSlate() && SUCCEEDED(swapchain->GetDesc(&desc)))
      HighDPI::Refresh(desc.OutputWindow);
}

void OnPresent(State& state, DeviceData& device_data, const Options& options, const Tonemap::Options* tonemap)
{
   if (options.tonemap)
      Tonemap::Present(state.tone);
   if (IsUE4OrLater(tonemap))
   {
      if (options.tonemap && tonemap)
         CombineLUT::OnPresent(tonemap->lut, Settings::IsEnabled());
      // Before the console tweaks, which leave the console variables it owns alone
      if (options.resolution)
         UpdateDynamicResolution(device_data);
      if (options.super_resolution)
      {
         ViewBuffer::Install();
         SuperResolution::Present(state.sr, device_data);
         ViewBuffer::Present(state.views);
      }
      if (options.resolution)
         UpdateConsoleTweaks(state.tweaks, device_data.GetResolutions().output, Effects::SR::IsActive(), Settings::IsEnabled());
      if (options.game_speed_hook)
         GameSpeedHook::Update();
   }
   if (options.camera_hook)
      CameraHook::Update(IsUE3(tonemap) ? Version{3} : GetVersion(), options.camera_profile);
}

void OnDestroy(State& state, DeviceData& device_data, const Options& options)
{
   if (options.tonemap)
   {
      if (ID3D12Device* const* const device = std::get_if<ID3D12Device*>(&device_data.device); device && *device)
         CombineLUT::ReleaseDeviceObjects(*device);
   }
   if (options.resolution)
      UpdateConsoleTweaks(state.tweaks, {}, false, false);
}

void OnDrawDevelopment()
{
   Console::DrawEditor();
}
} // namespace UE
} // namespace Engine
} // namespace Luma
