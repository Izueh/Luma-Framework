#pragma once

#include <cstdint>

namespace FF7R {
namespace LevelStreamingCache {
void Install();
void SetEnabled(bool enabled);
bool IsEnabled();
void SetPreloadZoneCount(int32_t count);
int32_t GetPreloadZoneCount();
void SetMaxCachedLevels(int32_t max_levels);
int32_t GetMaxCachedLevels();
} // namespace LevelStreamingCache
} // namespace FF7R
