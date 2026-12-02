#include "Compat/Middleware/Middleware.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <vector>

#include <Windows.h>
#include <Psapi.h>

#include "Compat/Middleware/FfxHooks.hpp"
#include "Compat/Middleware/NgxHooks.hpp"
#include "Compat/Middleware/StreamlineHooks.hpp"
#include "Compat/Middleware/XeSSHooks.hpp"
#include "Log/Log.hpp"
#include "Settings/SettingKeys.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compat {
namespace Middleware {
namespace {
constexpr std::array<std::string_view, 3> FORCE_HDR_LABELS = {"Game Default", "Force Off", "Force On"};

constexpr std::array SETTINGS = {
   Settings::Setting{
      .key = Settings::Core::MIDDLEWARE_MIRROR_RESOURCES.key,
      .label = "Mirror Middleware Resources",
      .tooltip = "Substitute Luma's upgraded mirrors for resources passed to game-shipped DLSS, FSR, XeSS, and Streamline.",
      .category = "Middleware",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
   },
   Settings::Setting{
      .key = Settings::Core::MIDDLEWARE_FORCE_HDR.key,
      .label = "Force Native SR HDR Flag",
      .tooltip = "Override the HDR input flag passed to game-shipped SR (DLSS, FSR, XeSS). Game Default uses the mod's option.",
      .category = "Middleware",
      .visibility = Settings::Visibility::Test,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = FORCE_HDR_LABELS,
   },
};

// NGX DLSS create flags (nvsdk_ngx_defs.h)
constexpr int NGX_DLSS_FLAG_IS_HDR = 1 << 0;
constexpr int NGX_DLSS_FLAG_AUTO_EXPOSURE = 1 << 6;

// FFX upscale create flags (ffx_upscale.h)
constexpr uint32_t FFX_UPSCALE_FLAG_HDR = 1u << 0;
constexpr uint32_t FFX_UPSCALE_FLAG_AUTO_EXPOSURE = 1u << 5;

// XeSS init flags (xess.h)
constexpr uint32_t XESS_FLAG_LDR_INPUT_COLOR = 1u << 6;
constexpr uint32_t XESS_FLAG_ENABLE_AUTOEXPOSURE = 1u << 8;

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

const Options& GetOptions()
{
   return options;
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
   Ffx::OnModuleLoaded(name, base);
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
      Log::Info("Middleware: native game frame generation active ({})", native_fg_provider);
   }
}

bool ShouldMirrorResources()
{
   if (!Settings::IsEnabled() || !options.mirror_resources)
      return false;
   return Settings::Get(Settings::Core::MIDDLEWARE_MIRROR_RESOURCES);
}

std::optional<bool> GetForceHdr()
{
   if (!Settings::IsEnabled())
      return std::nullopt;
   const uint32_t setting = Settings::Get(Settings::Core::MIDDLEWARE_FORCE_HDR).value;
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

int ApplyNgxDlssCreateFlags(int flags, const SrOptions& opts)
{
   if (opts.force_hdr.has_value())
   {
      if (*opts.force_hdr)
         flags |= NGX_DLSS_FLAG_IS_HDR;
      else
         flags &= ~NGX_DLSS_FLAG_IS_HDR;
   }
   if (opts.force_auto_exposure.has_value())
   {
      if (*opts.force_auto_exposure)
         flags |= NGX_DLSS_FLAG_AUTO_EXPOSURE;
      else
         flags &= ~NGX_DLSS_FLAG_AUTO_EXPOSURE;
   }
   return flags;
}

uint32_t ApplyFfxUpscaleCreateFlags(uint32_t flags, const SrOptions& opts)
{
   if (opts.force_hdr.has_value())
   {
      if (*opts.force_hdr)
         flags |= FFX_UPSCALE_FLAG_HDR;
      else
         flags &= ~FFX_UPSCALE_FLAG_HDR;
   }
   if (opts.force_auto_exposure.has_value())
   {
      if (*opts.force_auto_exposure)
         flags |= FFX_UPSCALE_FLAG_AUTO_EXPOSURE;
      else
         flags &= ~FFX_UPSCALE_FLAG_AUTO_EXPOSURE;
   }
   return flags;
}

uint32_t ApplyXeSSInitFlags(uint32_t flags, const SrOptions& opts)
{
   if (opts.force_hdr.has_value())
   {
      if (*opts.force_hdr)
         flags &= ~XESS_FLAG_LDR_INPUT_COLOR;
      else
         flags |= XESS_FLAG_LDR_INPUT_COLOR;
   }
   if (opts.force_auto_exposure.has_value())
   {
      if (*opts.force_auto_exposure)
         flags |= XESS_FLAG_ENABLE_AUTOEXPOSURE;
      else
         flags &= ~XESS_FLAG_ENABLE_AUTOEXPOSURE;
   }
   return flags;
}
} // namespace Middleware
} // namespace Compat
} // namespace Luma
