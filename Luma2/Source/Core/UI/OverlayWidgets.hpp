#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "UI/UI.hpp"

namespace Luma {
namespace UI {
namespace Widgets {

struct StageName
{
   std::string_view abbreviation;
   std::string_view title;
   std::string_view name;
};

inline constexpr std::array<StageName, 8> STAGE_NAMES = {{
   {"VS", "Vertex", "vertex"},
   {"HS", "Hull", "hull"},
   {"DS", "Domain", "domain"},
   {"GS", "Geometry", "geometry"},
   {"PS", "Pixel", "pixel"},
   {"CS", "Compute", "compute"},
   {"AS", "Amplification", "amplification"},
   {"MS", "Mesh", "mesh"},
}};

enum class Chip : uint8_t
{
   None,
   Nvidia,
   Amd,
   Intel,
   Idle,
};

struct StatusItem
{
   const char* icon = nullptr;
   std::string text;
   Tone tone = Tone::Info;
   std::string tooltip;
   // A small bar after the text, for work in progress: [0, 1], negative for unknown length
   std::optional<float> progress;
   Chip chip = Chip::None;
};

// Notifications' toasts in the screen corner, also while the overlay is closed
void DrawToasts();

void StatusBar(std::span<const StatusItem> items);
} // namespace Widgets
} // namespace UI
} // namespace Luma
