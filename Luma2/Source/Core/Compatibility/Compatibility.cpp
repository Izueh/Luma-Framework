#include "Compatibility/CompatibilityModule.hpp"
#include "Compatibility/CompatibilityKeys.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <vector>

#include <Windows.h>
#include <Psapi.h>

#include "Compatibility/CompatibilityInternal.hpp"
#include "Log/Log.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace {
constexpr std::array<std::string_view, 3> FORCE_HDR_LABELS = {"Default", "Force Off", "Force On"};

constexpr std::array SETTINGS = {
   Settings::Setting{
      .key = Compatibility::Keys::COMPATIBILITY_MIRROR_RESOURCES.key,
      .label = "Mirror Native SR and FG Resources",
      .tooltip = "Substitute Luma's upgraded mirrors for resources passed to game-shipped DLSS, FSR, XeSS, and Streamline.",
      .section = Settings::Section::Compatibility,
      .visibility = Settings::Visibility::Test,
      .default_value = true,
   },
   Settings::Setting{
      .key = Compatibility::Keys::COMPATIBILITY_FORCE_HDR.key,
      .label = "Native SR HDR Override",
      .tooltip = "Override the HDR input flag passed to game-shipped SR (DLSS, FSR, XeSS). Default follows the mod's choice if specified, otherwise the game's. Force Off clears the flag. Force On sets it. This does not transform pixel values. Changes may require the game to recreate the upscaler.",
      .section = Settings::Section::Compatibility,
      .visibility = Settings::Visibility::Test,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = FORCE_HDR_LABELS,
   },
};

Options options;
std::atomic<bool> started = false;
std::atomic<bool> ngx_hooked = false;
std::atomic<bool> streamline_hooked = false;
std::atomic<bool> ffx_hooked = false;
std::atomic<bool> xess_hooked = false;
std::atomic<bool> xess_fg_hooked = false;
std::atomic<bool> native_fg_active = false;
std::atomic<uint64_t> sr_calls = 0;
std::atomic<uint64_t> fg_calls = 0;
std::atomic<uint64_t> mirrored_resources = 0;
std::atomic<uint64_t> hdr_overrides = 0;

std::mutex provider_mutex;
std::string native_fg_provider;
} // namespace

void SetOptions(const Options& value)
{
   options = value;
}

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
}

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || !started.load(std::memory_order_acquire))
      return;
   Ngx::OnModuleLoaded(name, base);
   Streamline::OnModuleLoaded(name, base);
   FidelityFX::OnModuleLoaded(name, base);
   XeSS::OnModuleLoaded(name, base);
}

void Start()
{
   if (started.exchange(true, std::memory_order_acq_rel))
      return;

   std::vector<HMODULE> loaded(256);
   DWORD needed = 0;
   while (EnumProcessModules(GetCurrentProcess(), loaded.data(), DWORD(loaded.size() * sizeof(HMODULE)), &needed) &&
      needed > loaded.size() * sizeof(HMODULE))
      loaded.resize(needed / sizeof(HMODULE));
   loaded.resize(needed / sizeof(HMODULE));
   for (HMODULE module : loaded)
   {
      wchar_t name[MAX_PATH];
      if (const DWORD length = GetModuleBaseNameW(GetCurrentProcess(), module, name, MAX_PATH); length > 0)
         OnModuleLoaded(std::wstring_view(name, length), module);
   }
}

bool HasNativeFg()
{
   return native_fg_active.load(std::memory_order_relaxed);
}

void RecordNativeFgActive(std::string_view provider)
{
   const bool first = !native_fg_active.exchange(true, std::memory_order_acq_rel);
   std::scoped_lock lock(provider_mutex);
   if (first || native_fg_provider != provider)
   {
      native_fg_provider = std::string(provider);
      Log::Info("Compatibility: the game's own frame generation runs ({})", native_fg_provider);
   }
}

// A direct call from the executable is positive evidence. A wrapper or plugin needs its own integration evidence.
bool IsGameCaller(const void* address)
{
   MEMORY_BASIC_INFORMATION info = {};
   return VirtualQuery(address, &info, sizeof(info)) && info.AllocationBase == GetModuleHandleW(nullptr);
}

bool ShouldMirrorResources()
{
   if (!Settings::IsEnabled() || !options.mirror_resources)
      return false;
   return Settings::Get(Compatibility::Keys::COMPATIBILITY_MIRROR_RESOURCES);
}

std::optional<bool> GetForceHdr()
{
   if (!Settings::IsEnabled())
      return std::nullopt;
   const uint32_t setting = Settings::Get(Compatibility::Keys::COMPATIBILITY_FORCE_HDR).value;
   if (setting == 1)
      return false;
   if (setting == 2)
      return true;
   return options.sr.force_hdr;
}

std::optional<bool> GetForceAutoExposure()
{
   return Settings::IsEnabled() ? options.sr.force_auto_exposure : std::nullopt;
}

std::optional<float> GetForcePreExposure()
{
   return Settings::IsEnabled() ? options.sr.force_pre_exposure : std::nullopt;
}

std::optional<uint32_t> GetForceRenderPreset()
{
   return Settings::IsEnabled() ? options.sr.force_render_preset : std::nullopt;
}

void MarkNgxHooked()
{
   ngx_hooked.store(true, std::memory_order_relaxed);
}

void MarkStreamlineHooked()
{
   streamline_hooked.store(true, std::memory_order_relaxed);
}

void MarkFfxHooked()
{
   ffx_hooked.store(true, std::memory_order_relaxed);
}

void MarkXeSSHooked()
{
   xess_hooked.store(true, std::memory_order_relaxed);
}

void MarkXeSSFgHooked()
{
   xess_fg_hooked.store(true, std::memory_order_relaxed);
}

void RecordSrCall()
{
   sr_calls.fetch_add(1, std::memory_order_relaxed);
}

void RecordFgCall()
{
   fg_calls.fetch_add(1, std::memory_order_relaxed);
}

void RecordMirroredResource(uint64_t count)
{
   mirrored_resources.fetch_add(count, std::memory_order_relaxed);
}

void RecordHdrOverride()
{
   hdr_overrides.fetch_add(1, std::memory_order_relaxed);
}

Status GetStatus()
{
   Status result;
   result.ngx_hooked = ngx_hooked.load(std::memory_order_relaxed);
   result.streamline_hooked = streamline_hooked.load(std::memory_order_relaxed);
   result.ffx_hooked = ffx_hooked.load(std::memory_order_relaxed);
   result.xess_hooked = xess_hooked.load(std::memory_order_relaxed);
   result.xess_fg_hooked = xess_fg_hooked.load(std::memory_order_relaxed);
   result.native_fg_active = native_fg_active.load(std::memory_order_relaxed);
   {
      std::scoped_lock lock(provider_mutex);
      result.native_fg_provider = native_fg_provider;
   }
   result.sr_calls = sr_calls.load(std::memory_order_relaxed);
   result.fg_calls = fg_calls.load(std::memory_order_relaxed);
   result.mirrored_resources = mirrored_resources.load(std::memory_order_relaxed);
   result.hdr_overrides = hdr_overrides.load(std::memory_order_relaxed);
   return result;
}
} // namespace Compatibility
} // namespace Luma
