#include "Settings/SettingsRegistry.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Settings/Settings.hpp"
#include "Utils/Debug.hpp"
#include "Utils/Overloaded.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Settings {
namespace {

std::string_view WithoutPrefix(std::string_view key, std::string_view prefix)
{
   if (key.size() > prefix.size() + 1 && key.starts_with(prefix) && key[prefix.size()] == '.')
      key.remove_prefix(prefix.size() + 1);
   return key;
}

std::vector<std::string_view> SplitKey(std::string_view dotted)
{
   std::vector<std::string_view> parts;
   while (!dotted.empty())
   {
      const size_t dot = dotted.find('.');
      if (dot == std::string_view::npos)
      {
         parts.push_back(dotted);
         break;
      }
      if (dot > 0)
         parts.push_back(dotted.substr(0, dot));
      dotted.remove_prefix(dot + 1);
   }
   return parts;
}

// Preserve literal recipe identities and define names, including embedded dots.
std::vector<std::string> ResolvePath(const Setting& setting, Kind kind)
{
   std::vector<std::string> path;
   if (setting.placement)
   {
      for (auto segment : setting.placement->tables)
         path.emplace_back(segment);
      path.emplace_back(setting.placement->leaf);
      return path;
   }

   std::string_view key = setting.key;
   switch (kind)
   {
   case Kind::Define:
      if (const auto* define = std::get_if<Sources::Define>(&setting.source))
         return {"Defines", std::string(define->name)};
      return {"Defines", std::string(WithoutPrefix(key, "Defines"))};
   case Kind::Recipe:
      if (const auto* recipe = std::get_if<Sources::Recipe>(&setting.source))
         return {"Recipes", std::string(recipe->identity), recipe->env.empty() ? "Enabled" : std::string(recipe->env)};
      return {"Recipes", std::string(WithoutPrefix(key, "Recipes"))};
   case Kind::Development:
   case Kind::Luma:
      // Some development controls appear alongside their provider in the normal settings tab.
      if (key.starts_with("Development.") || key.starts_with("Luma."))
         break;
      path.emplace_back(kind == Kind::Development ? "Development" : "Luma");
      break;
   case Kind::Game:
   {
      const auto table = setting.game_table.empty() ? GetCategory(setting) : setting.game_table;
      path.emplace_back("Game");
      path.emplace_back(table);
      key = WithoutPrefix(key, table);
      break;
   }
   }
   for (auto segment : SplitKey(key))
      path.emplace_back(segment);
   return path;
}

// Scalars (every type but strings fits in 32 bits) are atomics, readable from any thread. Strings are read under a lock.
struct Entry
{
   Setting setting;
   std::atomic<uint32_t> bits = 0;
   std::string text; // Under strings_mutex
   Value launch_value; // Presenting thread (written before any other reads it)

   // Views in the registered descriptor point into this fixed-address entry.
   std::vector<std::string> path;
   std::vector<std::string_view> tables;
   std::string key_storage;
   std::string label_storage;
   std::string tooltip_storage;
   std::string category_storage;
   std::string game_table_storage;
   std::string format_storage;
   std::vector<std::string> enum_label_storage;
   std::vector<std::string_view> enum_label_views;
   std::string source_storage_a;
   std::string source_storage_b;

   Entry(const Setting& descriptor, std::vector<std::string> resolved) : setting(descriptor), path(std::move(resolved))
   {
      tables.assign(path.begin(), path.end() - 1);
      setting.placement = Placement{tables, path.back()};

      const auto copy = [](std::string_view& view, std::string& storage) {
         if (!view.empty())
         {
            storage.assign(view);
            view = storage;
         }
      };
      copy(setting.key, key_storage);
      copy(setting.label, label_storage);
      copy(setting.tooltip, tooltip_storage);
      copy(setting.category, category_storage);
      copy(setting.game_table, game_table_storage);
      if (auto* fmt = std::get_if<std::string_view>(&setting.format))
         copy(*fmt, format_storage);
      if (!setting.enum_labels.empty())
      {
         enum_label_storage.reserve(setting.enum_labels.size());
         enum_label_views.reserve(setting.enum_labels.size());
         for (std::string_view label : setting.enum_labels)
         {
            enum_label_storage.emplace_back(label);
            enum_label_views.emplace_back(enum_label_storage.back());
         }
         setting.enum_labels = enum_label_views;
      }
      if (auto* define = std::get_if<Sources::Define>(&setting.source))
         copy(define->name, source_storage_a);
      else if (auto* recipe = std::get_if<Sources::Recipe>(&setting.source))
      {
         copy(recipe->identity, source_storage_a);
         copy(recipe->env, source_storage_b);
      }
   }
};

struct StringHash
{
   using is_transparent = void;

   size_t operator()(std::string_view text) const { return std::hash<std::string_view>{}(text); }
};

// The startup index is immutable once launch values are recorded: later registrations go in a separate index so startup settings are still read without a lock. Entries stay at fixed addresses in the deque.
using EntryIndex = std::unordered_map<std::string, Entry*, StringHash, std::equal_to<>>;
std::deque<Entry> entries;
EntryIndex startup_entries;
EntryIndex late_entries;
std::shared_mutex entries_mutex; // Late index and enumeration against registrations
bool launch_values_recorded = false; // Presenting thread only
std::vector<ChangeListener> change_listeners;
// Lock order: queue_mutex is never held with strings_mutex
std::mutex strings_mutex;
std::mutex queue_mutex;
std::vector<std::pair<std::string, Value>> queued;
// Cached lock-free copy of Settings::Core::ENABLED, read on every bind/draw
std::atomic<bool> luma_enabled = false;

Entry* FindEntry(std::string_view key)
{
   if (const auto it = startup_entries.find(key); it != startup_entries.end())
      return it->second;
   std::shared_lock lock(entries_mutex);
   const auto it = late_entries.find(key);
   return it != late_entries.end() ? it->second : nullptr;
}

uint32_t ToBits(const Value& value)
{
   return std::visit([]<typename T>(const T& typed) -> uint32_t {
      if constexpr (std::is_same_v<T, bool>)
         return typed ? 1u : 0u;
      else if constexpr (std::is_same_v<T, int32_t>)
         return uint32_t(typed);
      else if constexpr (std::is_same_v<T, float>)
         return std::bit_cast<uint32_t>(typed);
      else if constexpr (std::is_same_v<T, Key>)
         return typed.code;
      else
         return 0u;
   },
      value);
}

Value Load(const Entry& entry)
{
   const uint32_t bits = entry.bits.load(std::memory_order_acquire);
   return std::visit([&]<typename T>(const T&) -> Value {
      if constexpr (std::is_same_v<T, bool>)
         return bits != 0;
      else if constexpr (std::is_same_v<T, int32_t>)
         return int32_t(bits);
      else if constexpr (std::is_same_v<T, float>)
         return std::bit_cast<float>(bits);
      else if constexpr (std::is_same_v<T, Key>)
         return Key{bits};
      else
      {
         std::scoped_lock lock(strings_mutex);
         return entry.text;
      }
   },
      entry.setting.default_value);
}

void Store(Entry& entry, const Value& value)
{
   if (const std::string* text = std::get_if<std::string>(&value))
   {
      std::scoped_lock lock(strings_mutex);
      entry.text = *text;
      return;
   }
   const uint32_t bits = ToBits(value);
   entry.bits.store(bits, std::memory_order_release);
   if (entry.setting.key == Core::ENABLED.key)
      luma_enabled.store(bits != 0, std::memory_order_relaxed);
}

float ToFloat(const Value& value)
{
   if (const bool* typed = std::get_if<bool>(&value))
      return *typed ? 1.f : 0.f;
   if (const int32_t* typed = std::get_if<int32_t>(&value))
      return float(*typed);
   if (const float* typed = std::get_if<float>(&value))
      return *typed;
   return 0.f;
}

int32_t ToInt(const Value& value)
{
   if (const bool* typed = std::get_if<bool>(&value))
      return *typed ? 1 : 0;
   if (const int32_t* typed = std::get_if<int32_t>(&value))
      return *typed;
   return 0;
}

void ApplySource(const Setting& setting, const Value& value)
{
   if (const Sources::Binding* binding = std::get_if<Sources::Binding>(&setting.source))
   {
      std::visit(
         Overloaded{
            [&](float* target) {
               if (target)
                  *target = binding->parse ? binding->parse(ToFloat(value)) : ToFloat(value);
            },
            [&](int32_t* target) {
               if (target)
                  *target = ToInt(value);
            },
         },
         binding->target);
   }
   // A define's or a recipe's change is Shaders' (a change listener): nothing to write
}

template <typename T>
std::optional<T> ParseNumber(std::string_view text)
{
   T number{};
   const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
   if (error != std::errc() || end != text.data() + text.size())
      return std::nullopt;
   return number;
}

bool IsDefineRegistered(std::string_view name)
{
   return std::ranges::any_of(entries, [name](const Entry& entry) {
      const Sources::Define* define = std::get_if<Sources::Define>(&entry.setting.source);
      return define && define->name == name;
   });
}

bool IsRangeValid(const Setting& setting)
{
   if (!setting.range)
      return true;
   const bool is_numeric = std::holds_alternative<int32_t>(setting.default_value) || std::holds_alternative<float>(setting.default_value);
   return is_numeric && setting.range->min.index() == setting.default_value.index() && setting.range->max.index() == setting.default_value.index();
}

bool AreLabelsValid(const Setting& setting)
{
   return setting.enum_labels.empty() || (std::holds_alternative<int32_t>(setting.default_value) && !setting.range);
}

bool IsBindingValid(const Setting& setting)
{
   const Sources::Binding* binding = std::get_if<Sources::Binding>(&setting.source);
   if (!binding)
      return true;
   const bool is_integer = std::holds_alternative<int32_t>(setting.default_value) || std::holds_alternative<bool>(setting.default_value);
   if (std::holds_alternative<float*>(binding->target))
      return is_integer || std::holds_alternative<float>(setting.default_value);
   return is_integer && !binding->parse;
}
} // namespace

bool Register(std::span<const Setting> settings, Kind kind)
{
   bool all_registered = true;
   for (const Setting& setting : settings)
   {
      if (!IsRangeValid(setting))
      {
         Log::Error("Settings: skipping setting \"{}\", its range doesn't suit its type", setting.key);
         all_registered = false;
         continue;
      }
      if (!AreLabelsValid(setting))
      {
         Log::Error("Settings: skipping setting \"{}\", only an int without a range can have labels", setting.key);
         all_registered = false;
         continue;
      }
      if (!IsBindingValid(setting))
      {
         Log::Error("Settings: skipping setting \"{}\", its binding doesn't suit its type", setting.key);
         all_registered = false;
         continue;
      }
      auto path = ResolvePath(setting, kind);
      Entry* entry;
      {
         std::unique_lock lock(entries_mutex);
         if (setting.key.empty() || startup_entries.contains(setting.key) || late_entries.contains(setting.key))
         {
            lock.unlock();
            Log::Error("Settings: skipping setting with empty or duplicate key \"{}\"", setting.key);
            all_registered = false;
            continue;
         }
         if (const auto* define = std::get_if<Sources::Define>(&setting.source); define && IsDefineRegistered(define->name))
         {
            lock.unlock();
            Log::Error("Settings: skipping \"{}\", define {} is already registered", setting.key, define->name);
            all_registered = false;
            continue;
         }
         // A TOML scalar cannot also be a table. Compare whole segments, never dotted strings.
         const auto conflict = std::ranges::find_if(entries, [&](const Entry& existing) {
            const auto common = std::min(path.size(), existing.path.size());
            return std::equal(path.begin(), path.begin() + common, existing.path.begin());
         });
         if (conflict != entries.end() || std::ranges::any_of(path, [](const auto& part) { return part.empty(); }))
         {
            lock.unlock();
            Log::Error("Settings: invalid or conflicting TOML path for {}", setting.key);
            all_registered = false;
            continue;
         }
         entry = &entries.emplace_back(setting, std::move(path));
         entry->setting.kind = kind;
         Store(*entry, Clamp(setting, setting.default_value));
         entry->launch_value = Load(*entry);
         (launch_values_recorded ? late_entries : startup_entries).emplace(setting.key, entry);
      }
      if (std::holds_alternative<Sources::Binding>(setting.source))
         ApplySource(setting, Load(*entry));
   }
   return all_registered;
}

bool SetDefault(std::string_view key, const Value& value)
{
   Entry* entry = FindEntry(key);
   if (!entry || entry->setting.default_value.index() != value.index())
      return false;
   const Value clamped_value = Clamp(entry->setting, value);
   const bool at_default = Load(*entry) == Clamp(entry->setting, entry->setting.default_value);
   entry->setting.default_value = clamped_value;
   if (at_default)
   {
      Store(*entry, clamped_value);
      ApplySource(entry->setting, clamped_value);
   }
   return true;
}

bool SetRange(std::string_view key, const Range& range)
{
   Entry* entry = FindEntry(key);
   if (!entry || !entry->setting.range || range.min.index() != entry->setting.default_value.index() ||
      range.max.index() != entry->setting.default_value.index())
      return false;
   entry->setting.range = range;
   entry->setting.default_value = Clamp(entry->setting, entry->setting.default_value);
   const Value value = Load(*entry);
   if (const Value clamped_value = Clamp(entry->setting, value); clamped_value != value)
   {
      Store(*entry, clamped_value);
      ApplySource(entry->setting, clamped_value);
   }
   return true;
}

void RecordLaunchValues()
{
   for (Entry& entry : entries)
      entry.launch_value = Load(entry);
   launch_values_recorded = true;
}

std::optional<Value> GetLaunchValue(std::string_view key)
{
   const Entry* entry = FindEntry(key);
   return entry ? std::optional(entry->launch_value) : std::nullopt;
}

bool ChangedSinceLaunch(const Setting& setting)
{
   const Entry* entry = FindEntry(setting.key);
   return entry && Load(*entry) != entry->launch_value;
}

bool IsRestartPending(const Setting& setting)
{
   return setting.requires_restart && setting.requires_restart(setting);
}

void AddChangeListener(ChangeListener listener)
{
   change_listeners.push_back(listener);
}

void Clear()
{
   entries.clear();
   startup_entries.clear();
   late_entries.clear();
   launch_values_recorded = false;
   change_listeners.clear();
   luma_enabled.store(false, std::memory_order_relaxed);
   std::scoped_lock lock(queue_mutex);
   queued.clear();
}

bool IsEnabled()
{
   return luma_enabled.load(std::memory_order_relaxed);
}

const Setting* Find(std::string_view key)
{
   const Entry* entry = FindEntry(key);
   return entry ? &entry->setting : nullptr;
}

std::optional<Value> GetValue(std::string_view key)
{
   const Entry* entry = FindEntry(key);
   return entry ? std::optional(Load(*entry)) : std::nullopt;
}

bool Set(std::string_view key, const Value& value)
{
   Entry* entry = FindEntry(key);
   if (!entry || entry->setting.default_value.index() != value.index())
      return false;
   const Value effective_value = entry->setting.normalize ? entry->setting.normalize(entry->setting, value) : value;
   const Value clamped_value = Clamp(entry->setting, effective_value);
   if (clamped_value == Load(*entry))
      return true;
   Store(*entry, clamped_value);
   ApplySource(entry->setting, clamped_value);
   for (const ChangeListener listener : change_listeners)
      listener(entry->setting, clamped_value);
   return true;
}

void Queue(std::string_view key, Value value)
{
   std::scoped_lock lock(queue_mutex);
   queued.emplace_back(std::string(key), std::move(value));
}

void ApplyQueued()
{
   std::vector<std::pair<std::string, Value>> changes;
   {
      std::scoped_lock lock(queue_mutex);
      changes.swap(queued);
   }
   for (const auto& [key, value] : changes)
      Set(key, value);
}

bool Reset(std::string_view key)
{
   const Setting* setting = Find(key);
   return setting && Set(key, setting->default_value);
}

void ForEach(const std::function<void(const Setting& setting, const Value& value)>& function)
{
   std::vector<const Entry*> snapshot;
   {
      std::shared_lock lock(entries_mutex);
      snapshot.reserve(entries.size());
      for (const Entry& entry : entries)
         snapshot.push_back(&entry);
   }
   for (const Entry* entry : snapshot)
      function(entry->setting, Load(*entry));
}

std::string_view GetCategory(const Setting& setting)
{
   switch (setting.section)
   {
   case Section::Header: return "Luma";
   case Section::SuperResolution: return "Super Resolution";
   case Section::FrameGeneration: return "Frame Generation";
   case Section::Display: return "Display";
   case Section::UnrealEngine: return setting.category.empty() ? "Unreal Engine" : setting.category;
   case Section::Recipes: return "Recipes";
   case Section::Overlay: return "Overlay";
   case Section::System: return "System";
   case Section::Swapchain: return "Swapchain";
   case Section::Resources: return "Resources";
   case Section::Compatibility: return "Compatibility";
   case Section::ReShade: return "ReShade";
   case Section::Defines: return "Shader Defines";
   case Section::Composition: return "Display Composition";
   case Section::DevSliders: return "Dev Sliders";
   case Section::Validation: return "Validation";
   case Section::Shaders: return "Shaders";
   case Section::Game: return setting.category.empty() ? DEFAULT_CATEGORY : setting.category;
   }
   return DEFAULT_CATEGORY;
}

std::string_view GetKindName(Kind kind)
{
   constexpr std::string_view NAMES[] = {"Game", "Luma", "Define", "Recipe", "Development"};
   return NAMES[size_t(kind)];
}

Value Clamp(const Setting& setting, const Value& value)
{
   return std::visit([&setting]<typename T>(T typed) -> Value {
      if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, std::string> || std::is_same_v<T, Key>)
      {
         return typed;
      }
      else
      {
         if constexpr (std::is_same_v<T, int32_t>)
         {
            if (!setting.enum_labels.empty())
               return std::clamp(typed, 0, int32_t(setting.enum_labels.size()) - 1);
         }
         return (setting.range && setting.range->clamp) ? std::clamp(typed, std::get<T>(setting.range->min), std::get<T>(setting.range->max)) : typed;
      }
   },
      value);
}

bool IsVisibleInBuild(Visibility visibility)
{
   switch (visibility)
   {
   case Visibility::Test:
#if TEST || DEVELOPMENT
      return true;
#else
      return false;
#endif
   case Visibility::Development:
#if DEVELOPMENT
      return true;
#else
      return false;
#endif
   default: return true;
   }
}

std::string_view GetTypeName(const Setting& setting)
{
   if (!setting.enum_labels.empty())
      return "enum";
   constexpr std::string_view NAMES[] = {"bool", "int", "float", "string", "key"};
   static_assert(std::size(NAMES) == std::variant_size_v<Value>);
   return NAMES[setting.default_value.index()];
}

std::optional<Value> Parse(const Setting& setting, std::string_view text)
{
   return std::visit([&]<typename T>(const T&) -> std::optional<Value> {
      if constexpr (std::is_same_v<T, bool>)
      {
         if (text == "1" || text == "true")
            return Value(true);
         if (text == "0" || text == "false")
            return Value(false);
         return std::nullopt;
      }
      else if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, float>)
      {
         if constexpr (std::is_same_v<T, int32_t>)
         {
            for (size_t i = 0; i < setting.enum_labels.size(); i++)
            {
               if (setting.enum_labels[i] == text)
                  return Value(int32_t(i));
            }
         }
         if (const std::optional<T> number = ParseNumber<T>(text))
            return Value(*number);
         return std::nullopt;
      }
      else if constexpr (std::is_same_v<T, std::string>)
      {
         return Value(std::string(text));
      }
      else
      {
         if (const std::optional<uint32_t> code = ParseNumber<uint32_t>(text))
            return Value(Key{*code});
         return std::nullopt;
      }
   },
      setting.default_value);
}
} // namespace Settings
} // namespace Luma
