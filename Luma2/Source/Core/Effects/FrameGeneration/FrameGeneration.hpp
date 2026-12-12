#pragma once

#include <optional>

namespace Luma {
namespace Effects {
namespace FG {
// Game::Options::fg: Luma's own Frame Generation (Compatibility handles the game's). Its depth, motion vectors and camera come from
// Effects::SR's inputs, with its conventions unless overridden here.
struct Options
{
   bool enable = false;
   bool ui_premultiplied_alpha = true;
   std::optional<bool> inverted_depth;
   std::optional<bool> mvs_jittered;
   std::optional<float> mvs_x_scale;
   std::optional<float> mvs_y_scale;
};

// IsSelected and Luma is on
bool ShouldGenerate();

} // namespace FG
} // namespace Effects
} // namespace Luma
