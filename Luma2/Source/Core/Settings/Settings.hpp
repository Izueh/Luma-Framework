#pragma once

#include <array>
#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace Luma {
namespace Settings {
struct EnumIndex
{
   int32_t value = 0;

   friend constexpr bool operator==(const EnumIndex&, const EnumIndex&) = default;
};

// A keyboard key, as a Windows virtual key code
struct Key
{
   uint32_t code = 0;

   friend constexpr bool operator==(const Key&, const Key&) = default;
};

// A setting with a string default can't be in a constexpr array, declare it const
using Value = std::variant<bool, int32_t, float, EnumIndex, std::string, Key>;

// For int32_t and float settings, of the same type as the default value: Range{0, 10} or Range{0.f, 1.f}
struct Range
{
   Value min;
   Value max;
   // When false, the slider still spans [min, max], but manual input / Set() / TOML can go outside it
   bool clamp = true;
};

enum class Visibility : uint8_t
{
   Release, // Always shown
   Test, // Test and development builds
   Development, // Development builds
};

namespace Sources {
// Nothing: read it with Get<T>() or a change listener
struct Value
{
};

// Writes the value (as a float: bools are 0 or 1, enums their index) to a variable, usually a field of the Luma settings
// cbuffer, through `parse` if set.
struct Binding
{
   float* target = nullptr;
   float (*parse)(float value) = nullptr;
};

// A shader define: Shaders listens to the changes and recompiles
struct Define
{
   std::string_view name;
};

// Enables a shader patch (a recipe), or sets one of its environment values: Shaders::Patching listens to the changes and patches again
struct Recipe
{
   std::string_view identity;
   std::string_view env; // Empty for the recipe's on/off switch
};
} // namespace Sources

using Source = std::variant<Sources::Value, Sources::Binding, Sources::Define, Sources::Recipe>;

// Who registered a setting, by the call it used. The settings view and the TOML file group by it.
enum class Kind : uint8_t
{
   Game, // Settings::Register: [Game.<Category>] in the file
   Luma, // Core's own: [Luma.<Module>] (or [Luma] for top-level keys)
   Define, // A shader define, Luma's or the game's (Shaders::Defines::Add): [Defines], by the define's name
   Recipe, // A recipe's switch or environment value (Shaders::Patching): [Recipes."<identity>"]
   Development, // The dev sliders and Development tools: [Development] / [Development.<Module>], in the Development tab
};

// Declare as static arrays: the registry doesn't copy the strings. The value lives in the registry.
struct Setting
{
   // Unique across categories. Luma's own start with "Luma.", defines' with "Defines.", which games don't use. In the file, the
   // dotted hierarchy maps to nested tables: "Luma.Overlay.Key" is Key in [Luma.Overlay], "Defines.UI_DRAW_TYPE" UI_DRAW_TYPE in [Defines].
   std::string_view key;
   std::string_view label;
   std::string_view tooltip;
   std::string_view category; // UI section and TOML table
   Visibility visibility = Visibility::Release;
   Value default_value = false;
   std::optional<Range> range;
   std::string_view format = "%.3f"; // Of float sliders
   std::span<const std::string_view> enum_labels;
   Source source;
   // Sliders apply while dragging, for a cheap effect worth previewing (paper white). Otherwise on release.
   bool live = false;
   // Whether its value waits for the next launch, asked whenever it's shown: Settings::ChangedSinceLaunch for one read at startup, or its own check for one that some changes reach live (the FG provider). The overlay and MCP flag it then. Null: never.
   bool (*requires_restart)(const Setting& setting) = nullptr;
   // A row that makes no sense now (paper white in SDR). One that can't be changed now says why instead: Settings::Compatibility.
   bool (*is_visible)() = nullptr;
   Kind kind = Kind::Game;
};

// A setting's key with its value type: typed reads and writes, a wrong type is a compile error. Core's are in Settings::Core below.
template <typename T>
struct Id
{
   std::string_view key;
};

using ChangeListener = void (*)(const Setting& setting, const Value& value);

inline constexpr std::string_view DEFAULT_CATEGORY = "General";

// One writer: Set, Reset, Register and the listeners run on the presenting thread, at the present boundary (the overlay draws
// there, MCP jobs run there). Other threads Queue their changes. Reads of scalar settings registered at startup are lock-free.
// Strings and lookups outside the startup index take a lock.

// Plain settings (`Value` and `Binding` sources), the game's by default. Returns false and skips a setting with a duplicate or empty key, a define name already registered, or a range that doesn't suit its type.
bool Register(std::span<const Setting> settings, Kind kind = Kind::Game);
// A later registration step's default for a registered setting (a game's Init over Core's): its value follows while it's still the old default. No listener runs. False if the key doesn't exist or the type differs.
bool SetDefault(std::string_view key, const Value& value);

template <typename T, typename U>
   requires std::same_as<T, U>
bool SetDefault(Id<T> id, U value)
{
   return SetDefault(id.key, Value(std::move(value)));
}

// A registered int or float setting's range once it's known at runtime (a display's refresh rate): clamps its value and default.
// No listener runs. False if the key doesn't exist, has no range or the type differs. Register it with the widest range it can take,
// so a saved value outside the first range isn't clamped when loaded.
bool SetRange(std::string_view key, const Range& range);

void AddChangeListener(ChangeListener listener);
const Setting* Find(std::string_view key);
std::optional<Value> GetValue(std::string_view key);

// The default constructed "T" if the key doesn't exist or has a different type. By key: for TOML, MCP and the UI.
template <typename T>
T Get(std::string_view key)
{
   if (const std::optional<Value> value = GetValue(key))
   {
      if (const T* typed_value = std::get_if<T>(&*value))
         return *typed_value;
   }
   return T{};
}

template <typename T>
T Get(Id<T> id)
{
   return Get<T>(id.key);
}

// Clamps the value. False if the key doesn't exist or the value has a different type.
bool Set(std::string_view key, const Value& value);

template <typename T, typename U>
   requires std::same_as<T, U>
bool Set(Id<T> id, U value)
{
   return Set(id.key, Value(std::move(value)));
}

bool Reset(std::string_view key);

// From any thread: applied by ApplyQueued, at the next present
void Queue(std::string_view key, Value value);

template <typename T, typename U>
   requires std::same_as<T, U>
void Queue(Id<T> id, U value)
{
   Queue(id.key, Value(std::move(value)));
}

// Global mod enable switch (Settings::Core::ENABLED). Tracking keeps running while off so re-enabling needs no catch-up.
// Lock-free, safe from any thread.
bool IsEnabled();
} // namespace Settings
} // namespace Luma

namespace Luma {
namespace Settings {
namespace Core {
// Everything Luma does to the image, at once (Settings::IsEnabled)
inline constexpr Id<bool> ENABLED = {"Luma.Enabled"};
// Development and Test: asserts as toasts instead of a message box (Notifications::Options)
inline constexpr Id<bool> SILENT_ASSERTS = {"Luma.Advanced.SilentAsserts"};
inline constexpr Id<Key> ENABLED_KEY = {"Luma.EnabledKey"};
inline constexpr Id<Key> OVERLAY_KEY = {"Luma.Overlay.Key"};
inline constexpr Id<float> OVERLAY_FONT_SIZE = {"Luma.Overlay.FontSize"};
// Of the overlay's window background, in percent
inline constexpr Id<float> OVERLAY_OPACITY = {"Luma.Overlay.Opacity"};
// The overlay's white on an HDR swapchain, in nits
inline constexpr Id<float> OVERLAY_HDR_PAPER_WHITE = {"Luma.Overlay.HdrPaperWhite"};
// Development builds: overlay runs in its own standalone OS window instead of inside the game window
inline constexpr Id<bool> OVERLAY_DETACHED = {"Luma.Overlay.Detached"};
// What the real swapchain presents (Display::Swapchain::OutputMode, Auto first): applied at the next present
inline constexpr Id<Settings::EnumIndex> OUTPUT_MODE = {"Luma.Display.OutputMode"};
// Shader-driven HDR vs SDR mode on an HDR swapchain (0 HDR, 1 SDR): live, without resizing the swapchain
inline constexpr Id<Settings::EnumIndex> DISPLAY_MODE = {"Luma.Display.Mode"};
// LumaSettings' white levels in HDR, in nits: PeakWhite defaults to the display's peak (0 in Luma.toml means default)
inline constexpr Id<float> PEAK_WHITE = {"Luma.Display.PeakWhite"};
inline constexpr Id<bool> LINK_OS_WHITE_LEVEL = {"Luma.Display.LinkOsWhiteLevel"};
inline constexpr Id<float> PAPER_WHITE = {"Luma.Display.PaperWhite"};
inline constexpr Id<float> UI_PAPER_WHITE = {"Luma.Display.UIPaperWhite"};
inline constexpr Id<Settings::EnumIndex> COMPOSITION_GAMMA_CORRECTION = {"Luma.Display.GammaCorrectionType"};
inline constexpr Id<Settings::EnumIndex> COMPOSITION_POST_PROCESS_SPACE = {"Luma.Development.Composition.PostProcessSpaceType"};
inline constexpr Id<bool> COMPOSITION_EARLY_DISPLAY_ENCODING = {"Luma.Development.Composition.EarlyDisplayEncoding"};
inline constexpr Id<Settings::EnumIndex> COMPOSITION_VANILLA_ENCODING = {"Luma.Development.Composition.VanillaEncodingType"};
inline constexpr Id<Settings::EnumIndex> COMPOSITION_GAMUT_MAPPING = {"Luma.Development.Composition.GamutMappingType"};
inline constexpr Id<Settings::EnumIndex> COMPOSITION_UI_DRAW_TYPE = {"Luma.Development.Composition.UIDrawType"};
inline constexpr Id<bool> COMPOSITION_TEST_2X_ZOOM = {"Luma.Development.Composition.Test2xZoom"};
inline constexpr Id<Settings::EnumIndex> COMPOSITION_SPLIT_VIEW_MODE = {"Luma.Development.Composition.SplitViewMode"};
inline constexpr Id<bool> COMPOSITION_SPLIT_VIEW_NATIVE = {"Luma.Development.Composition.SplitViewNativeImpl"};
// Development builds: display composition's stage bypasses (Display::Composition::Stage, in its order)
inline constexpr std::array<Id<bool>, 6> COMPOSITION_STAGES = {{
   {"Luma.Development.Composition.StageDecode"},
   {"Luma.Development.Composition.StageUI"},
   {"Luma.Development.Composition.StageGammaCorrection"},
   {"Luma.Development.Composition.StageGamutMapping"},
   {"Luma.Development.Composition.StageScale"},
   {"Luma.Development.Composition.StageDevelopmentViews"},
}};
// Development builds: the game is told the display is SDR and doesn't support HDR (Display::Spoofing)
inline constexpr Id<bool> SPOOF_SDR_DISPLAY = {"Luma.Display.SpoofSdrDisplay"};
// HDR10 metadata (the display's peak) on an HDR10 swapchain
inline constexpr Id<bool> HDR_METADATA = {"Luma.Display.HdrMetadata"};
// Focus-loss messages hidden from the game's window so Alt-Tab doesn't pause it
inline constexpr Id<bool> SUPPRESS_FOCUS_LOSS = {"Luma.Display.SuppressFocusLoss"};
// Test builds: Display::Swapchain::Mode (the game's choice first), from the game's next swapchain
inline constexpr Id<Settings::EnumIndex> SWAPCHAIN_MODE = {"Luma.Swapchain.Mode"};
// Test builds: the real swapchain uses the flip model (HDR needs it), from the game's next swapchain
inline constexpr Id<bool> SWAPCHAIN_FLIP_MODEL = {"Luma.Swapchain.FlipModel"};
// Test builds: tearing allowed (VRR, uncapped frame rates in a window), from the game's next swapchain
inline constexpr Id<bool> SWAPCHAIN_TEARING = {"Luma.Swapchain.Tearing"};
// Test builds: the game gets a proxy of the swapchain (Hooks::SwapchainProxy), from the game's next swapchain
inline constexpr Id<bool> SWAPCHAIN_WRAP = {"Luma.Swapchain.Wrap"};
// Test builds: exclusive fullscreen replaced by a borderless window (the game's choice first)
inline constexpr Id<Settings::EnumIndex> SWAPCHAIN_FULLSCREEN = {"Luma.Swapchain.Fullscreen"};
// Development builds: what the Auto output mode follows (Display::Swapchain::AutoSource, the game's choice first)
inline constexpr Id<Settings::EnumIndex> SWAPCHAIN_AUTO_SOURCE = {"Luma.Development.Swapchain.AutoSource"};
// Development builds: the real swapchain's size over the game's (composition scales), from the game's next swapchain or resize
inline constexpr Id<float> SWAPCHAIN_SCALE = {"Luma.Development.SwapchainScale"};
// Test builds: "ReShade64.dll" next to Luma is loaded, from the game's next start
inline constexpr Id<bool> LOAD_RESHADE = {"Luma.ReShade.Load"};
// Test builds: Luma registers as a ReShade add-on, so its present work runs before ReShade's effects, from the game's next start
inline constexpr Id<bool> RESHADE_BRIDGE = {"Luma.ReShade.Bridge"};
// The most background jobs (System::Jobs) that run at once
inline constexpr Id<int32_t> WORKER_THREADS = {"Luma.Advanced.WorkerThreads"};
// Luma's mirrors of the game's textures swapped in (Resources::Mirrors), Development
inline constexpr Id<bool> UPGRADES = {"Luma.Resources.Upgrades"};
// Chain propagation mode for indirect texture upgrades (Resources::Chains), Development
inline constexpr Id<Settings::EnumIndex> CHAINS = {"Luma.Resources.Chains"};
// Resolution scaling of mirrors and viewports (Resources::Scaling), Development
inline constexpr Id<bool> SCALING = {"Luma.Resources.Scaling"};
// Luma's mirrors of the game's samplers swapped in (Resources::Samplers), Development
inline constexpr Id<bool> SAMPLERS = {"Luma.Resources.Samplers"};
// Resource pooling and deferred destruction (Resources::Pool), Test
inline constexpr Id<bool> RESOURCE_POOL = {"Luma.Resources.Pool"};
// Development builds: replaces the sampler LOD bias offset (0 until SR sets one)
inline constexpr Id<bool> SAMPLERS_CUSTOM_BIAS = {"Luma.Development.Samplers.CustomBias"};
inline constexpr Id<float> SAMPLERS_BIAS = {"Luma.Development.Samplers.Bias"};
inline constexpr Id<Settings::EnumIndex> SR_TYPE = {"Luma.Upscaling.Type"};
inline constexpr Id<Settings::EnumIndex> SR_DLSS_PRESET = {"Luma.Upscaling.DlssPreset"};
inline constexpr Id<Settings::EnumIndex> SR_FSR4_MODEL = {"Luma.Upscaling.Fsr4Model"};
inline constexpr Id<float> SR_VELOCITY_FACTOR = {"Luma.Upscaling.FsrVelocityFactor"};
inline constexpr Id<Settings::EnumIndex> SR_AUTO_EXPOSURE = {"Luma.Upscaling.AutoExposure"};
inline constexpr Id<bool> SR_DEBUG_VIEW = {"Luma.Development.SR.DebugView"};
inline constexpr Id<float> SR_PRE_EXPOSURE = {"Luma.Development.SR.PreExposure"};
inline constexpr Id<Settings::EnumIndex> FG_TYPE = {"Luma.FG.Type"};
inline constexpr Id<Settings::EnumIndex> FG_MULTIPLIER = {"Luma.FG.Multiplier"};
inline constexpr Id<Settings::EnumIndex> FG_LOW_LATENCY = {"Luma.FG.LowLatency"};
// Each FG backend has its own debug views
inline constexpr Id<Settings::EnumIndex> FG_XESS_FG_DEBUG_VIEW = {"Luma.Development.FG.XeSSFG.DebugView"};
inline constexpr Id<Settings::EnumIndex> FG_DLSS_G_DEBUG_VIEW = {"Luma.Development.FG.DLSSG.DebugView"};
inline constexpr Id<Settings::EnumIndex> FG_FSR_FG_DEBUG_VIEW = {"Luma.Development.FG.FSRFG.DebugView"};
// Game-shipped SR and FG (Compatibility). The keys keep their first name so saved settings carry over
inline constexpr Id<bool> COMPATIBILITY_MIRROR_RESOURCES = {"Luma.Middleware.MirrorResources"};
inline constexpr Id<Settings::EnumIndex> COMPATIBILITY_FORCE_HDR = {"Luma.Middleware.ForceHdr"};
inline constexpr Id<Settings::EnumIndex> UE_DYNAMIC_RESOLUTION = {"Luma.Resolution.DynamicResolution"};
inline constexpr Id<float> UE_DRS_MIN_SCALE = {"Luma.Resolution.MinScale"};
inline constexpr Id<float> UE_DRS_MAX_SCALE = {"Luma.Resolution.MaxScale"};
inline constexpr Id<float> UE_MAX_FPS = {"Luma.Resolution.MaxFps"};
inline constexpr Id<bool> AUTO_COMPILE = {"Luma.Shaders.AutoCompile"};
// Development and Test builds: writes the game's shaders to Luma/Shaders/Dump
inline constexpr Id<bool> DUMP_SHADERS = {"Luma.Development.DumpShaders"};
// Development builds: D3D11/D3D12 debug layer, from the game's next start
inline constexpr Id<bool> DEBUG_LAYER = {"Luma.Development.DebugLayer"};
// Development builds: D3D12's debug layer with GPU-based validation, from the game's next start
inline constexpr Id<bool> GPU_VALIDATION = {"Luma.Development.GpuValidation"};
// Development builds: D3D12's Device Removed Extended Data (breadcrumbs, page faults), logged when the device is lost, from the next start
inline constexpr Id<bool> DRED = {"Luma.Development.Dred"};
// Development builds: DevSetting01 to 10 of LumaSettings
inline constexpr std::array<Id<float>, 10> DEV_SETTINGS = {{
   {"Luma.Development.Setting01"},
   {"Luma.Development.Setting02"},
   {"Luma.Development.Setting03"},
   {"Luma.Development.Setting04"},
   {"Luma.Development.Setting05"},
   {"Luma.Development.Setting06"},
   {"Luma.Development.Setting07"},
   {"Luma.Development.Setting08"},
   {"Luma.Development.Setting09"},
   {"Luma.Development.Setting10"},
}};
} // namespace Core
} // namespace Settings

namespace Shaders {
namespace Defines {
// One of Luma's shader defines: its setting and the name it's compiled with. Its key is "Defines.<name>", as a game's.
template <typename T>
struct Id : Settings::Id<T>
{
   std::string_view name;
};
} // namespace Defines
} // namespace Shaders
} // namespace Luma

namespace Luma {
namespace Settings {
namespace Compatibility {
struct Rule
{
   std::string_view id;
   std::string_view setting;
   // One option of an enum setting, or the whole setting
   std::optional<int32_t> option;
   // The reason the user is shown while the rule applies, empty when it doesn't. Cheap: the UI asks every frame it draws the row.
   std::optional<std::string> (*check)() = nullptr;
   // What a blocked option is applied as (scRGB as HDR10). Without one, features handle the blocked value themselves.
   std::optional<int32_t> fallback;
};

// A rule whose id is registered already replaces it
void Register(std::span<const Rule> rules);

// Why the setting, or its `option`, can't be picked now
std::optional<std::string> GetDisabledReason(std::string_view setting);
std::optional<std::string> GetDisabledReason(std::string_view setting, int32_t option);
// Applies a blocked option's fallback without changing its stored value.
int32_t GetEffectiveOption(std::string_view setting, int32_t option);

inline EnumIndex GetEffective(Id<EnumIndex> id)
{
   return {GetEffectiveOption(id.key, Get(id).value)};
}

std::vector<std::string_view> GetRuleIds();
} // namespace Compatibility
} // namespace Settings
} // namespace Luma
