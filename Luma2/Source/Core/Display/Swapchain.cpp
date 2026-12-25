#include "Display/Swapchain.hpp"
#include "Display/DisplayKeys.hpp"

#include <array>
#include <span>

#include "Game/GameRegistry.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/WindowPolicy.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {
namespace {

Options options;

constexpr std::array<std::string_view, 4> OUTPUT_MODES = {"Auto", "HDR10", "scRGB", "SDR"};
constexpr std::array<std::string_view, 3> MODES = {"Mirror", "In place", "Native"};
constexpr std::array<std::string_view, 2> FULLSCREEN = {"Borderless", "Exclusive"};
constexpr std::array<std::string_view, 2> AUTO_SOURCES = {"Display", "Game"};

// ---- Compatibility rules ----

std::optional<std::string> GetNoFlipModelReason(std::string_view what)
{
   if (Settings::Get(Display::Keys::SWAPCHAIN_FLIP_MODEL))
      return std::nullopt;
   return std::format("{} needs the flip model (Swapchain > Flip Model)", what);
}

constexpr std::array RULES = {
   Settings::Compatibility::Rule{
      .id = "swapchain.hdr10-flip-model", .setting = Display::Keys::OUTPUT_MODE.key, .option = 1, .check = [] { return GetNoFlipModelReason("HDR"); }, .fallback = 3, .prerequisite = true},
   Settings::Compatibility::Rule{
      .id = "swapchain.scrgb-flip-model", .setting = Display::Keys::OUTPUT_MODE.key, .option = 2, .check = [] { return GetNoFlipModelReason("HDR"); }, .fallback = 3, .prerequisite = true},
   Settings::Compatibility::Rule{
      .id = "swapchain.tearing-flip-model", .setting = Display::Keys::SWAPCHAIN_TEARING.key, .check = [] { return GetNoFlipModelReason("Tearing"); }},
   Settings::Compatibility::Rule{.id = "swapchain.scale-mirror",
      .setting = Display::Keys::SWAPCHAIN_SCALE.key,
      .check = []() -> std::optional<std::string> {
         if (GetMode() == Mode::Mirror)
            return std::nullopt;
         return "Mirror swapchain mode only";
      }},
   Settings::Compatibility::Rule{.id = "swapchain.tearing-compatibility-mode",
      .setting = Display::Keys::SWAPCHAIN_TEARING.key,
      .check = []() -> std::optional<std::string> {
         if (!IsCompatibilityMode())
            return std::nullopt;
         return "Off when Compatibility Mode is enabled (Swapchain > Compatibility Mode)";
      }},
};

const std::array LUMA_SETTINGS = {
   Settings::Setting{
      .key = Display::Keys::OUTPUT_MODE.key,
      .label = "Output Format",
      .tooltip = "The format sent to the display. Display Mode separately controls HDR or SDR appearance. Switches live in Mirror mode; in In place mode the picture changes to SDR immediately and "
                 "the swapchain format updates on resize or restart.\n"
                 "Auto - Follows Windows HDR by default; the mod can also require the game's HDR option. SDR when HDR is unavailable or disabled\n"
                 "HDR10 - 10 bit PQ, BT.2020\nscRGB - 16 bit float, linear\nSDR - 8 bit gamma 2.2",
      .section = Settings::Section::Display,
      .default_value = 0,
      .enum_labels = OUTPUT_MODES,
      .is_visible = [] { return IsSupported() && ManagesOutput(GetMode()); },
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_MODE.key,
      .label = "Swapchain Mode",
      .tooltip = "Mirror - the game draws to Luma's textures and Luma presents\nIn place - the game draws to the real buffers, upgraded in place\nNative "
                 "- the game draws to the real buffers in its own format and color space, nothing composed and no "
                 "output mode; flip model, tearing and fullscreen as below",
      .section = Settings::Section::Swapchain,
      .visibility = Settings::Visibility::Test,
      .default_value = 0,
      .enum_labels = MODES,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_FLIP_MODEL.key,
      .label = "Flip Model",
      .tooltip = "Present with the flip model (needed for HDR, and for independent flip in a borderless window). Off presents as the game "
                 "asked, in SDR.",
      .section = Settings::Section::Swapchain,
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_TEARING.key,
      .label = "Allow Tearing",
      .tooltip = "Allows tearing with V-Sync off in a window (variable refresh rate, uncapped frame rates).",
      .section = Settings::Section::Swapchain,
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_WRAP.key,
      .label = "Use Swapchain Proxy",
      .tooltip = "The game gets a wrapper of the swapchain: Luma composes before any overlay's Present runs, and only the game "
                 "sees its own back buffers. Off, the game holds the real swapchain.",
      .section = Settings::Section::Swapchain,
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_COMPATIBILITY_MODE.key,
      .label = "Compatibility Mode",
      .tooltip = "Improves compatibility with tools and add-ons that take over presentation. Disables Luma's tearing and presents ReShade over Luma's finished image.\n"
                 "In DX11 games, Luma's frame generation is disabled in this mode.",
      .section = Settings::Section::Swapchain,
      .default_value = false,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = [] { return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12}); },
   },
   Settings::Setting{
      .key = Display::Keys::SUPPRESS_FOCUS_LOSS.key,
      .label = "Suppress Focus Loss",
      .tooltip = "Keeps the game from pausing when Alt-Tabbed by hiding focus-loss messages from its window.",
      .section = Settings::Section::Swapchain,
      .default_value = false,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE.key,
      .label = "Force DPI Aware",
      .tooltip = "Marks the process Per-Monitor V2 DPI aware so Windows does not scale the game window on high-DPI displays.",
      .section = Settings::Section::Swapchain,
      .default_value = false,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::HDR_METADATA.key,
      .label = "HDR10 Metadata",
      .tooltip = "In HDR10, tells the display the image's peak brightness is the display's own, so the display doesn't tone map it again.",
      .section = Settings::Section::Display,
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_FULLSCREEN.key,
      .label = "Fullscreen Mode",
      .tooltip = "Borderless - exclusive fullscreen becomes a borderless window covering the display\nExclusive - the game's exclusive "
                 "fullscreen is kept",
      .section = Settings::Section::Swapchain,
      .visibility = Settings::Visibility::Test,
      .default_value = 0,
      .enum_labels = FULLSCREEN,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
};

#if DEVELOPMENT
const std::array DEV_SETTINGS = {
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_AUTO_SOURCE.key,
      .label = "Automatic Output Source",
      .tooltip = "What the Auto output mode follows (the game sets it).\nDisplay - HDR when Windows has HDR on for the display\nGame - HDR "
                 "when the game asks for an HDR swapchain (turning Windows HDR on), SDR when it asks for SDR",
      .section = Settings::Section::Swapchain,
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = AUTO_SOURCES,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Display::Keys::SWAPCHAIN_SCALE.key,
      .label = "Swapchain Scale",
      .tooltip = "The real swapchain's size over the game's back buffer: composition scales the image (Mirror mode only).",
      .section = Settings::Section::Swapchain,
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Settings::Range{0.25f, 2.f},
      .format = "%.2f",
      .is_visible = &IsSupported,
   },
};
#endif

void ApplyOptionDefaults()
{
   if (Settings::Find(Display::Keys::SWAPCHAIN_MODE.key))
      Settings::SetDefault(Display::Keys::SWAPCHAIN_MODE, int32_t(options.mode));
   if (Settings::Find(Display::Keys::SWAPCHAIN_FULLSCREEN.key))
      Settings::SetDefault(Display::Keys::SWAPCHAIN_FULLSCREEN, options.borderless ? 0 : 1);
   if (Settings::Find(Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE.key))
      Settings::SetDefault(Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE, options.force_dpi_aware);
#if DEVELOPMENT
   if (Settings::Find(Display::Keys::SWAPCHAIN_AUTO_SOURCE.key))
      Settings::SetDefault(Display::Keys::SWAPCHAIN_AUTO_SOURCE, int32_t(options.auto_source));
#endif
}

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value& value)
{
   if (setting.key == Display::Keys::SUPPRESS_FOCUS_LOSS.key)
   {
      if (const bool* enabled = std::get_if<bool>(&value))
         System::Window::SetFocusLossSuppression(*enabled);
   }
}
} // namespace

void SetOptions(const Options& value)
{
   options = value;
   ApplyOptionDefaults();
}

const Options& GetOptions()
{
   return options;
}

bool IsSupported()
{
   return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12});
}

void Register()
{
   Settings::Register(LUMA_SETTINGS, Settings::Kind::Luma);
   Settings::Compatibility::Register(RULES);
#if DEVELOPMENT
   Settings::Register(DEV_SETTINGS, Settings::Kind::Development);
#endif
   ApplyOptionDefaults();
   System::Window::SetFocusLossSuppression(SuppressesFocusLoss());
   Settings::AddChangeListener(&OnSettingChanged);
}

void ApplyLaunchSettings()
{
   if (ForcesDpiAwareness())
      System::Window::EnablePerMonitorDpiAwareness();
}

Mode GetMode()
{
   switch (Settings::Get(Display::Keys::SWAPCHAIN_MODE))
   {
   case 0: return Mode::Mirror;
   case 1: return Mode::InPlace;
   case 2: return Mode::Native;
   default: return options.mode;
   }
}

bool ManagesOutput(Mode mode)
{
   return mode != Mode::Native;
}

bool UsesFlipModel()
{
   return Settings::Get(Display::Keys::SWAPCHAIN_FLIP_MODEL);
}

bool Wraps()
{
   return Settings::Get(Display::Keys::SWAPCHAIN_WRAP) || IsCompatibilityMode();
}

bool IsCompatibilityMode()
{
   const std::optional<Settings::Value> value = Settings::GetLaunchValue(Display::Keys::SWAPCHAIN_COMPATIBILITY_MODE.key);
   const bool* enabled = value ? std::get_if<bool>(&*value) : nullptr;
   return enabled && *enabled;
}

bool AllowsTearing()
{
   return UsesFlipModel() && Settings::Get(Display::Keys::SWAPCHAIN_TEARING) && !IsCompatibilityMode();
}

bool ForcesDpiAwareness()
{
   if (const std::optional<Settings::Value> value = Settings::GetLaunchValue(Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE.key))
   {
      if (const bool* enabled = std::get_if<bool>(&*value))
         return *enabled;
   }
   return Settings::Find(Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE.key)
      ? Settings::Get(Display::Keys::SWAPCHAIN_FORCE_DPI_AWARE)
      : options.force_dpi_aware;
}

bool IsBorderless()
{
   return Settings::Get(Display::Keys::SWAPCHAIN_FULLSCREEN) == 0;
}

bool SuppressesFocusLoss()
{
   return Settings::Get(Display::Keys::SUPPRESS_FOCUS_LOSS);
}

bool SetsHdrMetadata()
{
   return Settings::Get(Display::Keys::HDR_METADATA);
}

float GetScale()
{
#if DEVELOPMENT
   return Settings::Get(Display::Keys::SWAPCHAIN_SCALE);
#else
   return 1.f;
#endif
}

AutoSource GetAutoSource()
{
#if DEVELOPMENT
   return Settings::Get(Display::Keys::SWAPCHAIN_AUTO_SOURCE) == 1 ? AutoSource::Game : AutoSource::Display;
#else
   return options.auto_source;
#endif
}

OutputMode GetOutputMode(bool display_hdr, bool game_hdr)
{
   if (!UsesFlipModel() || !display_hdr)
      return OutputMode::Sdr;
   switch (Settings::Compatibility::GetEffective(Display::Keys::OUTPUT_MODE))
   {
   case 1: return OutputMode::Hdr10;
   case 2: return OutputMode::ScRgb;
   case 3: return OutputMode::Sdr;
   default:
      if (GetAutoSource() == AutoSource::Game && !game_hdr)
         return OutputMode::Sdr;
      // Auto takes the mod's HDR choice, as HDR10 while a rule blocks scRGB
      return options.hdr_output == OutputMode::ScRgb && Settings::Compatibility::GetDisabledReason(Display::Keys::OUTPUT_MODE.key, 2)
         ? OutputMode::Hdr10
         : options.hdr_output;
   }
}

bool RequestsHdr(bool game_hdr)
{
   if (!UsesFlipModel())
      return false;
   const int32_t picked = Settings::Get(Display::Keys::OUTPUT_MODE);
   return picked == 1 || picked == 2 || (picked == 0 && game_hdr && GetAutoSource() == AutoSource::Game);
}

std::string_view GetName(Mode mode)
{
   switch (mode)
   {
   case Mode::InPlace: return "InPlace";
   case Mode::Native: return "Native";
   default: return "Mirror";
   }
}

std::string_view GetName(OutputMode mode)
{
   switch (mode)
   {
   case OutputMode::Hdr10: return "HDR10";
   case OutputMode::ScRgb: return "scRGB";
   default: return "SDR";
   }
}
} // namespace Swapchain
} // namespace Display
} // namespace Luma
