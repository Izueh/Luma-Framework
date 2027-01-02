#include "UI/OverlayWindow.hpp"

#include <algorithm>

namespace Luma {
namespace UI {
namespace {

using Settings::Section;

std::optional<SettingsTab> GetTab(const Settings::Setting& setting)
{
   switch (setting.section)
   {
   case Section::Header: return std::nullopt;
   case Section::Overlay: return SettingsTab::Overlay;
   case Section::SuperResolution:
   case Section::FrameGeneration:
   case Section::Display:
   case Section::UnrealEngine:
   case Section::Game: return SettingsTab::Settings;
   case Section::Recipes: return setting.visibility == Settings::Visibility::Development ? SettingsTab::Framework : SettingsTab::Settings;
   case Section::DevSliders:
   case Section::Validation:
   case Section::Shaders: return SettingsTab::Development;
   case Section::System:
   case Section::Swapchain:
   case Section::Resources:
   case Section::Compatibility:
   case Section::ReShade:
   case Section::Defines:
   case Section::Composition: return SettingsTab::Framework;
   }
   return std::nullopt;
}
} // namespace

std::vector<SettingsSection> CollectSettingsSections(SettingsTab tab)
{
   std::vector<SettingsSection> sections;
   Settings::ForEach([&](const Settings::Setting& setting, const Settings::Value&) {
      if (GetTab(setting) != tab || !Settings::IsShown(setting))
         return;
      const Section id = setting.section;
      const auto title = Settings::GetCategory(setting);
      auto section = std::ranges::find_if(sections, [&](const SettingsSection& group) {
         return group.id == id && ((id != Section::Game && id != Section::UnrealEngine) || group.title == title);
      });
      if (section == sections.end())
      {
         const bool open = tab == SettingsTab::Settings || tab == SettingsTab::Overlay || id == Section::DevSliders;
         section = sections.insert(section, {id, title, {}, open});
      }
      if (id == Section::Defines && setting.kind != Settings::Kind::Define)
         section->settings.insert(section->settings.begin(), &setting);
      else
         section->settings.push_back(&setting);
   });
   std::erase_if(sections, [](const SettingsSection& section) {
      return section.id == Section::Defines && std::ranges::none_of(section.settings, [](const auto* row) { return row->kind == Settings::Kind::Define; });
   });
   // Stable ordering keeps game-authored categories in declaration order.
   std::ranges::stable_sort(sections, {}, &SettingsSection::id);
   return sections;
}
} // namespace UI
} // namespace Luma
