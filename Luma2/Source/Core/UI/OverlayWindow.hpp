#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "Common/Api.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma {
struct DeviceData;

namespace UI {
enum class SettingsTab : uint8_t
{
   Settings, // Upscaling, Frame Generation, Display, Resolution, Game categories, and non-dev Recipes
   Framework, // Development: "Framework" tab; Test/Release: "Advanced Settings" tab (Swapchain, ReShade, Shader Defines, etc.)
   Overlay, // Overlay appearance, keybind, and layout reset
   Development, // Development settings and the game's on_draw_development event
};

struct SettingsSection
{
   enum class Role : uint8_t
   {
      Settings, // Core settings
      Game, // A game's category
      Defines, // With the pending compile banner
      Development, // Development settings
   };

   std::string_view title;
   std::vector<const Settings::Setting*> settings;
   Role role = Role::Settings;
   bool default_open = true;
};

// Registration order, excluding empty sections.
std::vector<SettingsSection> CollectSettingsSections(SettingsTab tab = SettingsTab::Settings);

void RequestResetWindowLayout();

void DrawWindow(Api api, DeviceData* device_data);
} // namespace UI
} // namespace Luma
