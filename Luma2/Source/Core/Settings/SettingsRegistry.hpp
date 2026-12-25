#pragma once

#include <functional>

#include "Settings/Settings.hpp"

namespace Luma {
namespace Settings {

// Also removes change listeners.
void Clear();

// Startup, once the saved values loaded: the values the game starts with (one registered later starts with its value then)
void RecordLaunchValues();
std::optional<Value> GetLaunchValue(std::string_view key);
// Its value isn't the one the game started with (Setting::requires_restart for settings read once at startup)
bool ChangedSinceLaunch(const Setting& setting);
// A change of it waits for the next launch, now: its requires_restart says so
bool IsRestartPending(const Setting& setting);

void ApplyQueued();
// Registration order.
void ForEach(const std::function<void(const Setting& setting, const Value& value)>& function);

std::string_view GetCategory(const Setting& setting);
std::string_view GetKindName(Kind kind);
Value Clamp(const Setting& setting, const Value& value);
bool IsVisibleInBuild(Visibility visibility);

inline bool IsShown(const Setting& setting)
{
   return IsVisibleInBuild(setting.visibility) && (!setting.is_visible || setting.is_visible());
}

std::string_view GetTypeName(const Setting& setting);
// Parses `text` as a value of the setting's type: 0/1/true/false, numbers, an enum label or index, a key code
std::optional<Value> Parse(const Setting& setting, std::string_view text);
} // namespace Settings
} // namespace Luma
