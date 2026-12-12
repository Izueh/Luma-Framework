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

// Explicit TOML path. Registration copies the table segments and leaf.
struct Placement
{
   std::span<const std::string_view> tables;
   std::string_view leaf;
};

// Stable presentation identity, independent of display text and TOML placement.
enum class Section : uint8_t
{
   Header,
   SuperResolution,
   FrameGeneration,
   Display,
   UnrealEngine,
   Game,
   Overlay,
   System,
   Swapchain,
   Resources,
   Compatibility,
   ReShade,
   Defines,
   Recipes,
   Composition,
   DevSliders,
   Validation,
   Shaders,
};

// Declare as static arrays: the registry doesn't copy the strings. The value lives in the registry.
struct Setting
{
   // Unique across categories. Core keys start with "Luma." or "Development.", and defines with "Defines.". In the file, the
   // dotted hierarchy maps to nested tables: "Luma.Overlay.Key" is Key in [Luma.Overlay], "Defines.UI_DRAW_TYPE" UI_DRAW_TYPE in [Defines].
   std::string_view key;
   std::string_view label;
   std::string_view tooltip;
   Section section = Section::Game;
   std::string_view category; // Game-defined section title
   std::string_view game_table; // Stable table under Game. Defaults to category for older declarations.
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
   // A local reason this row cannot currently be changed, shared by all settings consumers.
   std::optional<std::string> (*disabled_reason)() = nullptr;
   Kind kind = Kind::Game;
   std::optional<Placement> placement;
   Value (*normalize)(const Setting&, const Value&) = nullptr;
   Value (*save_value)(const Setting&, const Value&) = nullptr;
};

// A setting's key with its value type: typed reads and writes, a wrong type is a compile error. Core's are in Settings::Core below.
template <typename T>
struct Id
{
   std::string_view key;
};

// Construct a descriptor with a typed default and a stable persistence path.
template <typename T>
constexpr Setting WithSchema(Id<T> id, Placement placement, T default_value, Setting setting)
{
   setting.key = id.key;
   setting.placement = placement;
   setting.default_value = std::move(default_value);
   return setting;
}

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
inline constexpr Id<bool> SILENT_ASSERTS = {"Luma.System.SilentAsserts"};
inline constexpr Id<Key> ENABLED_KEY = {"Luma.EnabledKey"};
// The most background jobs (System::Jobs) that run at once
inline constexpr Id<int32_t> WORKER_THREADS = {"Luma.System.WorkerThreads"};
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
   // Presentation requirements take precedence over provider preferences.
   bool prerequisite = false;
};

// A rule whose id is registered already replaces it
void Register(std::span<const Rule> rules);

struct OptionStatus
{
   std::optional<std::string> reason;
   std::optional<int32_t> fallback;
   std::string_view rule_id;
};

OptionStatus EvaluateOption(std::string_view setting, int32_t option);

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
