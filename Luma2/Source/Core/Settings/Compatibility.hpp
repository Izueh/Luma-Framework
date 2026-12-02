#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Settings/SettingsRegistry.hpp"

namespace Luma {
namespace Settings {
// What makes a setting, or one option of it, unavailable, and why. The feature that knows
// the condition registers the rule, even about another feature's setting (frame generation blocks the output mode's scRGB), so no
// feature asks another. The UI disables and explains, MCP refuses, and features read the effective value. A value from Luma.toml is
// never rewritten.
namespace Compatibility {
struct Rule
{
   // Stable rule id, "<feature>.<what>" ("fg.scrgb-output")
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
// The option features apply: the chosen one, or its rule's fallback while it's blocked
int32_t GetEffectiveOption(std::string_view setting, int32_t option);

inline EnumIndex GetEffective(Id<EnumIndex> id)
{
   return {GetEffectiveOption(id.key, Get(id).value)};
}

std::vector<std::string_view> GetRuleIds();
} // namespace Compatibility
} // namespace Settings
} // namespace Luma
