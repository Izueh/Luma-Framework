#include "Engine/UE3/Resolution.hpp"

#include <algorithm>
#include <array>
#include <string_view>

#include "Settings/Settings.hpp"

namespace Luma {
namespace Engine {
namespace UE3 {
namespace {
constexpr std::array<std::string_view, 5> QUALITY_LABELS = {"Native", "Quality", "Balanced", "Performance", "Ultra Performance"};
constexpr std::array<float, QUALITY_LABELS.size()> PERCENTAGES = {100.f, 66.667f, 58.001f, 50.001f, 33.334f};

const std::array SETTINGS = {
   Settings::Setting{
      .key = Resolution::Keys::UE3_RENDER_SCALE.key,
      .label = "Render Scale",
      .tooltip = "Controls UE3 static ScreenPercentage scaling (requires an active super resolution provider).",
      .section = Settings::Section::UnrealEngine,
      .default_value = Settings::EnumIndex{0},
      .enum_labels = QUALITY_LABELS,
   },
};
} // namespace

void EnableResolutionControls(int32_t default_quality_index)
{
   if (!Settings::Find(Resolution::Keys::UE3_RENDER_SCALE.key))
      Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::SetDefault(Resolution::Keys::UE3_RENDER_SCALE,
      Settings::EnumIndex{std::clamp(default_quality_index, 0, int32_t(QUALITY_LABELS.size()) - 1)});
}

float GetTargetScreenPercentage()
{
   const int32_t index = std::clamp(Settings::Get(Resolution::Keys::UE3_RENDER_SCALE).value, 0, int32_t(PERCENTAGES.size()) - 1);
   return PERCENTAGES[index];
}
} // namespace UE3
} // namespace Engine
} // namespace Luma
