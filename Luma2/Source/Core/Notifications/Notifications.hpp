#pragma once

#include <chrono>
#include <cstdint>
#include <string>

namespace Luma {
namespace Notifications {

enum class Kind : uint8_t
{
   Info,
   Success,
   Warning,
   Error,
};

using Duration = std::chrono::milliseconds;
inline constexpr Duration SHORT = Duration{4000};
inline constexpr Duration LONG = Duration{10000};

// Asserts show as error toasts instead of a message box, for games that lose input or crash when a window takes the focus.
struct Options
{
   bool silent_asserts = false;
};

// Any thread, also under the loader lock. Zero duration takes the kind's default; warnings and errors are logged.
void Post(Kind kind, std::string message, Duration duration = Duration::zero());
} // namespace Notifications
} // namespace Luma
