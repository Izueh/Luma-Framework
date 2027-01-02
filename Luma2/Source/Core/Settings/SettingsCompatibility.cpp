#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"

#include <algorithm>
#include <shared_mutex>

namespace Luma {
namespace Settings {
namespace Compatibility {
namespace {

// Lock order: never held with another lock, and no rule is checked with it held (a check may read settings)
std::shared_mutex mutex;
std::vector<Rule> rules;

std::vector<Rule> FindRules(std::string_view setting, std::optional<int32_t> option)
{
   std::shared_lock lock(mutex);
   std::vector<Rule> found;
   for (const Rule& rule : rules)
   {
      if (rule.setting == setting && rule.option == option)
         found.push_back(rule);
   }
   return found;
}

std::optional<std::string> Check(std::span<const Rule> found)
{
   for (const Rule& rule : found)
   {
      if (std::optional<std::string> reason = rule.check ? rule.check() : std::nullopt)
         return reason;
   }
   return std::nullopt;
}
} // namespace

void Register(std::span<const Rule> added)
{
   std::unique_lock lock(mutex);
   // A feature registered again (the tests do) replaces its rules
   for (const Rule& rule : added)
   {
      if (const auto it = std::ranges::find(rules, rule.id, &Rule::id); it != rules.end())
         *it = rule;
      else
         rules.push_back(rule);
   }
}

std::optional<std::string> GetDisabledReason(std::string_view setting)
{
   if (const Setting* descriptor = Find(setting); descriptor && descriptor->disabled_reason)
      if (std::optional<std::string> reason = descriptor->disabled_reason())
         return reason;
   return Check(FindRules(setting, std::nullopt));
}

OptionStatus EvaluateOption(std::string_view setting, int32_t option)
{
   OptionStatus status;
   for (const Rule& rule : FindRules(setting, option))
   {
      if (!rule.check)
         continue;
      auto reason = rule.check();
      if (!reason)
         continue;
      if (!status.reason || rule.prerequisite)
      {
         if (status.reason)
            *reason += "\n" + *status.reason;
         status.reason = std::move(reason);
         status.rule_id = rule.id;
      }
      else
         *status.reason += "\n" + *reason;
      if (rule.fallback && (!status.fallback || rule.prerequisite))
         status.fallback = rule.fallback;
   }
   // A blocked fallback (for example Auto without any supported provider) cannot be advertised as applied.
   if (status.fallback && Check(FindRules(setting, *status.fallback)))
      status.fallback.reset();
   return status;
}

std::optional<std::string> GetDisabledReason(std::string_view setting, int32_t option)
{
   return EvaluateOption(setting, option).reason;
}

int32_t GetEffectiveOption(std::string_view setting, int32_t option)
{
   return EvaluateOption(setting, option).fallback.value_or(option);
}

std::vector<std::string_view> GetRuleIds()
{
   std::shared_lock lock(mutex);
   std::vector<std::string_view> ids;
   for (const Rule& rule : rules)
      ids.push_back(rule.id);
   return ids;
}
} // namespace Compatibility
} // namespace Settings
} // namespace Luma
