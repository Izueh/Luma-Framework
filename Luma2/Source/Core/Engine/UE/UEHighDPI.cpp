#include "Engine/UE/HighDPI.hpp"
#include "Display/DisplayKeys.hpp"
#include "Display/Swapchain.hpp"
#include "Engine/UE/EngineVersion.hpp"
#include "Log/Log.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/MemoryScan.hpp"
#include <array>
#include <atomic>

namespace Luma {
namespace Engine {
namespace UE {
namespace HighDPI {
namespace {

// Constants
constexpr std::string_view ADVANCED_TABLE[] = {"Luma", "Engine", "Unreal", "Advanced"};
constexpr Settings::Id<bool> HIGH_DPI{"Luma.Engine.Unreal.Advanced.HighDPI"};

// State
std::atomic<uint8_t> g_status = 0; // 0 = not run, 1 = skipped, 2 = patched, 3 = not found, 4 = refreshed

// Helpers

bool IsEnabledAtLaunch()
{
   if (!Display::Swapchain::ForcesDpiAwareness()) return false;
   if (const std::optional<Settings::Value> value = Settings::GetLaunchValue(HIGH_DPI.key))
   {
      if (const bool* enabled = std::get_if<bool>(&*value)) return *enabled;
   }
   return Settings::Find(HIGH_DPI.key) ? Settings::Get(HIGH_DPI) : true;
}

std::optional<std::string> RequiresForceDpiAware()
{
   if (Settings::Find(Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE.key) && !Settings::Get(Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE))
      return "Requires Force DPI Aware (Swapchain > Force DPI Aware)";
   return std::nullopt;
}
} // namespace

void Register()
{
   static const std::array settings = {
      Settings::WithSchema(HIGH_DPI, {ADVANCED_TABLE, "HighDPI"}, true, Settings::Setting{
                                                                           .label = "Fix High-DPI Scaling",
                                                                           .tooltip = "Patches Unreal Engine's Slate bAllowHighDPIInGameMode flag so UI and viewport scaling work properly on high-DPI displays.",
                                                                           .section = Settings::Section::UnrealEngine,
                                                                           .category = "Unreal Engine - Advanced",
                                                                           .requires_restart = &Settings::ChangedSinceLaunch,
                                                                           .is_visible = [] { const uint32_t v = GetStaticVersion().Value(); return v == 0 || v >= 419; },
                                                                        }),
   };
   Settings::Register(settings, Settings::Kind::Luma);
   static constexpr Settings::Compatibility::Rule rules[] = {
      {.id = "ue.high-dpi.swapchain", .setting = HIGH_DPI.key, .check = &RequiresForceDpiAware},
   };
   Settings::Compatibility::Register(rules);
}

bool Prepare(uint32_t version)
{
   if (!IsEnabledAtLaunch() || version < 419)
   {
      g_status.store(1, std::memory_order_relaxed);
      Log::Info("UE::HighDPI: skipped (enabled={}, engine={})", IsEnabledAtLaunch(), version);
      return false;
   }
   constexpr wchar_t name[] = L"bAllowHighDPIInGameMode";
   constexpr wchar_t replacement = L'_';
   std::vector<System::Memory::BytePattern> pattern;
   for (auto b : std::as_bytes(std::span{name}))
      pattern.emplace_back(b);
   size_t patched = 0;
   for (auto* p : System::Memory::ScanModuleForPattern(pattern, nullptr, sizeof(wchar_t), false))
      if (System::Memory::PatchMemory(p, &replacement, sizeof(replacement)))
         ++patched;
   if (patched > 0)
   {
      g_status.store(2, std::memory_order_relaxed);
      Log::Info("UE::HighDPI: patched bAllowHighDPIInGameMode ({} match{})", patched, patched == 1 ? "" : "es");
      return true;
   }
   g_status.store(3, std::memory_order_relaxed);
   Log::Warning("UE::HighDPI: bAllowHighDPIInGameMode not found in executable");
   return false;
}

void Refresh(HWND window)
{
   if (!window || !IsEnabledAtLaunch()) return;
   const HDC screen = GetDC(nullptr);
   const int bits = screen ? GetDeviceCaps(screen, BITSPIXEL) : 32;
   if (screen) ReleaseDC(nullptr, screen);
   PostMessageW(window, WM_DISPLAYCHANGE, WPARAM(bits), MAKELPARAM(GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)));
   g_status.store(4, std::memory_order_relaxed);
   Log::Info("UE::HighDPI: sent WM_DISPLAYCHANGE to Slate window");
}

std::string_view GetStatus()
{
   switch (g_status.load(std::memory_order_relaxed))
   {
   case 1: return "Skipped";
   case 2: return "Patched";
   case 3: return "NotFound";
   case 4: return "Patched+Refreshed";
   default: return "Pending";
   }
}
} // namespace HighDPI
} // namespace UE
} // namespace Engine
} // namespace Luma
