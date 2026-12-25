#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "Notifications/Notifications.hpp"

namespace Luma {
namespace Notifications {

// The oldest go first past this
inline constexpr size_t MAX_SHOWN = 5;

struct Toast
{
   uint64_t id = 0;
   Kind kind = Kind::Info;
   std::string message;
   // Since it was posted, or last hovered
   std::chrono::steady_clock::time_point since;
   Duration duration = SHORT;
   bool copied = false;
};

void SetSilentAsserts(bool silent);
bool AreAssertsSilent();
// Tests and unattended runs: no box ever waits for a click, whatever the options say.
void ForceSilentAsserts();

// The assert macros (Utils/Debug.hpp). Logged, then: silent mode shows an error toast; with a message, a box where Yes breaks into the debugger; without one, the CRT's dialog in _DEBUG builds and an OK box otherwise.
void Assert(std::string_view expression, std::string_view message, const char* file, int line);

// For the overlay, each frame: the toasts still up, oldest first (expired ones are dropped here)
std::vector<Toast> GetToasts();
bool HasToasts();
// The pointer is over it: it stays up for its whole duration after the pointer leaves
void Hold(uint64_t id);
void MarkCopied(uint64_t id);
void ClearToasts();
} // namespace Notifications
} // namespace Luma
