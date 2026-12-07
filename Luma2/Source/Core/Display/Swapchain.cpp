#include "Display/Swapchain.hpp"

#include <array>
#include <span>

#include "Game/GameRegistry.hpp"
#include "Settings/Compatibility.hpp"
#include "Settings/SettingKeys.hpp"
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

// Compatibility rules
std::optional<std::string> GetNoFlipModelReason(std::string_view what)
{
   if (Settings::Get(Settings::Core::SWAPCHAIN_FLIP_MODEL))
      return std::nullopt;
   return std::format("{} needs the flip model (Swapchain > Flip Model)", what);
}

constexpr std::array RULES = {
   Settings::Compatibility::Rule{
      .id = "swapchain.hdr10-flip-model", .setting = Settings::Core::OUTPUT_MODE.key, .option = 1, .check = [] { return GetNoFlipModelReason("HDR"); }, .fallback = 3},
   Settings::Compatibility::Rule{
      .id = "swapchain.scrgb-flip-model", .setting = Settings::Core::OUTPUT_MODE.key, .option = 2, .check = [] { return GetNoFlipModelReason("HDR"); }, .fallback = 3},
   Settings::Compatibility::Rule{
      .id = "swapchain.tearing-flip-model", .setting = Settings::Core::SWAPCHAIN_TEARING.key, .check = [] { return GetNoFlipModelReason("Tearing"); }},
   Settings::Compatibility::Rule{.id = "swapchain.scale-mirror",
      .setting = Settings::Core::SWAPCHAIN_SCALE.key,
      .check = []() -> std::optional<std::string> {
         if (GetMode() == Mode::Mirror)
            return std::nullopt;
         return "Mirror swapchain mode only";
      }},
};

constexpr std::array LUMA_SETTINGS = {
   Settings::Setting{
      .key = Settings::Core::OUTPUT_MODE.key,
      .label = "Output Mode",
      .tooltip = "What the swapchain presents as. Switches live in Mirror mode; in In place mode SDR applies immediately in shaders and "
                 "the swapchain format updates on resize or restart.\n"
                 "Auto - HDR when the game's own HDR option is on (or, in a game without one, when Windows has HDR on for the display), "
                 "SDR otherwise\n"
                 "HDR10 - 10 bit PQ, BT.2020\nscRGB - 16 bit float, linear\nSDR - 8 bit gamma 2.2",
      .category = "Display",
      .default_value = Settings::EnumIndex{0},
      .enum_labels = OUTPUT_MODES,
      .is_visible = [] { return IsSupported() && ManagesOutput(GetMode()); },
   },
   Settings::Setting{
      .key = Settings::Core::SWAPCHAIN_MODE.key,
      .label = "Mode",
      .tooltip = "Mirror - the game draws to Luma's textures and Luma presents\nIn place - the game draws to the real buffers, upgraded in place\nNative "
                 "- the game draws to the real buffers in its own format and color space, nothing composed and no "
                 "output mode; flip model, tearing and fullscreen as below",
      .category = "Swapchain",
      .visibility = Settings::Visibility::Test,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = MODES,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Settings::Core::SWAPCHAIN_FLIP_MODEL.key,
      .label = "Flip Model",
      .tooltip = "Present with the flip model (needed for HDR, and for independent flip in a borderless window). Off presents as the game "
                 "asked, in SDR.",
      .category = "Swapchain",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Settings::Core::SWAPCHAIN_TEARING.key,
      .label = "Tearing",
      .tooltip = "Allows tearing with V-Sync off in a window (variable refresh rate, uncapped frame rates).",
      .category = "Swapchain",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Settings::Core::SWAPCHAIN_WRAP.key,
      .label = "Wrap",
      .tooltip = "The game gets a wrapper of the swapchain: Luma composes before any overlay's Present runs, and only the game "
                 "sees its own back buffers. Off, the game holds the real swapchain.",
      .category = "Swapchain",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Settings::Core::SUPPRESS_FOCUS_LOSS.key,
      .label = "Suppress Focus Loss",
      .tooltip = "Keeps the game from pausing when Alt-Tabbed by hiding focus-loss messages from its window.",
      .category = "Swapchain",
      .default_value = true,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Settings::Core::HDR_METADATA.key,
      .label = "HDR10 Metadata",
      .tooltip = "In HDR10, tells the display the image's peak brightness is the display's own, so the display doesn't tone map it again.",
      .category = "Swapchain",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Settings::Core::SWAPCHAIN_FULLSCREEN.key,
      .label = "Fullscreen",
      .tooltip = "Borderless - exclusive fullscreen becomes a borderless window covering the display\nExclusive - the game's exclusive "
                 "fullscreen is kept",
      .category = "Swapchain",
      .visibility = Settings::Visibility::Test,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = FULLSCREEN,
      .requires_restart = &Settings::ChangedSinceLaunch,
      .is_visible = &IsSupported,
   },
};

#if DEVELOPMENT
constexpr std::array DEV_SETTINGS = {
   Settings::Setting{
      .key = Settings::Core::SWAPCHAIN_AUTO_SOURCE.key,
      .label = "Auto Output Source",
      .tooltip = "What the Auto output mode follows (the game sets it).\nDisplay - HDR when Windows has HDR on for the display\nGame - HDR "
                 "when the game asks for an HDR swapchain (turning Windows HDR on), SDR when it asks for SDR",
      .category = "Display Composition",
      .visibility = Settings::Visibility::Development,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = AUTO_SOURCES,
      .is_visible = &IsSupported,
   },
   Settings::Setting{
      .key = Settings::Core::SWAPCHAIN_SCALE.key,
      .label = "Swapchain Scale",
      .tooltip = "The real swapchain's size over the game's back buffer: composition scales the image (Mirror mode only).",
      .category = "Display Composition",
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
   if (Settings::Find(Settings::Core::SWAPCHAIN_MODE.key))
      Settings::SetDefault(Settings::Core::SWAPCHAIN_MODE, Settings::EnumIndex{int32_t(options.mode)});
   if (Settings::Find(Settings::Core::SWAPCHAIN_FULLSCREEN.key))
      Settings::SetDefault(Settings::Core::SWAPCHAIN_FULLSCREEN, Settings::EnumIndex{options.borderless ? 0 : 1});
#if DEVELOPMENT
   if (Settings::Find(Settings::Core::SWAPCHAIN_AUTO_SOURCE.key))
      Settings::SetDefault(Settings::Core::SWAPCHAIN_AUTO_SOURCE, Settings::EnumIndex{int32_t(options.auto_source)});
#endif
}

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value& value)
{
   if (setting.key == Settings::Core::SUPPRESS_FOCUS_LOSS.key)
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

Mode GetMode()
{
   switch (Settings::Get(Settings::Core::SWAPCHAIN_MODE).value)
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
   return Settings::Get(Settings::Core::SWAPCHAIN_FLIP_MODEL);
}

bool Wraps()
{
   return Settings::Get(Settings::Core::SWAPCHAIN_WRAP);
}

bool AllowsTearing()
{
   return UsesFlipModel() && Settings::Get(Settings::Core::SWAPCHAIN_TEARING);
}

bool IsBorderless()
{
   return Settings::Get(Settings::Core::SWAPCHAIN_FULLSCREEN).value == 0;
}

bool SuppressesFocusLoss()
{
   return Settings::Get(Settings::Core::SUPPRESS_FOCUS_LOSS);
}

bool SetsHdrMetadata()
{
   return Settings::Get(Settings::Core::HDR_METADATA);
}

float GetScale()
{
#if DEVELOPMENT
   return Settings::Get(Settings::Core::SWAPCHAIN_SCALE);
#else
   return 1.f;
#endif
}

AutoSource GetAutoSource()
{
#if DEVELOPMENT
   return Settings::Get(Settings::Core::SWAPCHAIN_AUTO_SOURCE).value == 1 ? AutoSource::Game : AutoSource::Display;
#else
   return options.auto_source;
#endif
}

OutputMode GetOutputMode(OutputModeInputs inputs)
{
   if (!UsesFlipModel() || !inputs.display_hdr)
      return OutputMode::Sdr;
   switch (Settings::Compatibility::GetEffective(Settings::Core::OUTPUT_MODE).value)
   {
   case 1: return OutputMode::Hdr10;
   case 2: return OutputMode::ScRgb;
   case 3: return OutputMode::Sdr;
   default:
      if (GetAutoSource() == AutoSource::Game && !inputs.game_hdr)
         return OutputMode::Sdr;
      // Auto takes the mod's HDR choice, as HDR10 while a rule blocks scRGB
      return options.hdr_output == OutputMode::ScRgb && Settings::Compatibility::GetDisabledReason(Settings::Core::OUTPUT_MODE.key, 2)
         ? OutputMode::Hdr10
         : options.hdr_output;
   }
}

bool RequestsHdr(bool game_hdr)
{
   if (!UsesFlipModel())
      return false;
   const int32_t picked = Settings::Get(Settings::Core::OUTPUT_MODE).value;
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
