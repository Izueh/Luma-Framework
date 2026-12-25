#pragma once

#include <cstdint>

// Predictive level/State/CharaSpec preloading for FF7R, driven by the game's EnvironmentSet adjacency.
namespace FF7R {
namespace LevelStreaming {

void Install();
void SetEnabled(bool enabled);
void SetMaxRings(int32_t max_rings); // 0 = whole area (RAM-guarded), N >= 1 = cap reach to rings 1..N
void SetPaceVisibility(bool enabled);
} // namespace LevelStreaming
} // namespace FF7R
