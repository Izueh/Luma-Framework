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
   Settings, // Game and framework settings, including non-development recipes
   Framework, // Development: "Framework" tab; Test/Release: "Advanced Settings" tab (Swapchain, ReShade, Shader Defines, etc.)
   Overlay, // Overlay appearance, keybind, and layout reset
   Development, // Development settings and the game's on_draw_development event
};

struct SettingsSection
{
   Settings::Section id;
   std::string_view title;
   std::vector<const Settings::Setting*> settings;
   bool default_open = true;
};

// Section order, preserving game category registration order and excluding empty sections.
std::vector<SettingsSection> CollectSettingsSections(SettingsTab tab = SettingsTab::Settings);

void RequestResetWindowLayout();

void DrawWindow(Api api, DeviceData* device_data);
} // namespace UI
} // namespace Luma
