#pragma once

#include <cstdint>
#include <string_view>

namespace Luma {
namespace Profile {
namespace HitchRecorder {

int64_t GetTicks();
// `kind` must be a string literal.
void RecordEvent(const char* kind, const void* caller, int64_t start_ticks, int64_t end_ticks, std::string_view detail = {}, bool capture_stack = false);
} // namespace HitchRecorder
} // namespace Profile
} // namespace Luma
