#include "Luma.hpp"
#include "Engine/UE/UnrealEngine.hpp"
#include "ArkhamAdapter.hpp"

#ifndef _WIN64
#include <cwchar>
#endif

namespace Luma::Game {

void Init()
{
   SetInfo({.name = "Arkham Engine", .version = "2.0",
#ifdef _WIN64
      .description = "Temporal super resolution for Batman: Arkham Knight (Steam x64, D3D11).",
#else
      .description = "Temporal super resolution for Arkham Origins and City (D3D11) and Asylum (dgVoodoo2).",
#endif
      .state = DevelopmentState::WorkInProgress});

   const Arkham::Adapter* adapter = nullptr;
#ifdef _WIN64
   if (Arkham::knight.detect())
      adapter = &Arkham::knight;
#else
   wchar_t path[MAX_PATH]{};
   const auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
   if (length && length < MAX_PATH)
   {
      const auto* slash = std::wcsrchr(path, L'\\');
      const auto* name = slash ? slash + 1 : path;
      if (!_wcsicmp(name, L"BatmanOrigins.exe"))
         adapter = &Arkham::origins;
      else if (!_wcsicmp(name, L"BatmanAC.exe") || !_wcsicmp(name, L"BatmanAC_mem.exe"))
         adapter = &Arkham::city;
      else if (!_wcsicmp(name, L"ShippingPC-BmGame.exe"))
         adapter = &Arkham::asylum;
   }
#endif
   if (!adapter)
   {
      SetOptions({.supported_apis = {}});
      return;
   }
   Engine::UE::Options ue_options{
      // Knight tonemaps in compute shaders, which the UE3 HDR doesn't replace, but its LUT builders match: only half of the pair would change.
      // The other games' shaders haven't been checked, and none of them upgrades the targets the HDR output needs.
      .tonemap = false,
      .ue3_mode = true,
#ifndef _WIN64
      .ue3_renderer_hooks = true,
      .ue3_scene_motion = true,
      .ue3_overrides = adapter,
#endif
   };
   Engine::UE::Configure(ue_options);
   Options options{
      .cbuffers = {.settings_slot = 13, .data_slot = 12},
      .samplers = {.upgrade = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .auto_source = Display::Swapchain::AutoSource::Game},
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 1},
      .sr = {.enable = true, .hdr = true},
      .supported_apis = {Api::D3D11},
   };
   auto events = Arkham::Configure(*adapter, options);
   SetOptions(options);
   SetEvents(Events{.on_init_device = &Arkham::OnInitDevice, .on_init_swapchain = &Arkham::OnInitSwapchain, .on_present = &Arkham::OnPresent});
   SetEvents(events);
}
} // namespace Luma::Game

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
