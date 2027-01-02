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
};

// IsSelected and Luma is on
bool ShouldGenerate();

} // namespace FG
} // namespace Effects
} // namespace Luma
