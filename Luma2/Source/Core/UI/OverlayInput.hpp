#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include <Windows.h>

namespace Luma {
namespace UI {
namespace Input {

// Before saved settings load.
void Initialize();

// Luma never subclasses the window, as ReShade: other layers (dgVoodoo, Steam's overlay) put their own procedures on it, and a chain that
// has Luma twice recurses until the stack overflows. Messages come from the message queue hooks.
void Attach(HWND window);
// From the message queue hooks, for the attached window or a child: handles the toggle key and feeds the overlay while it's open. True if the game must not see it.
bool HandleMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
void Detach(HWND window);

// Consumes the next key from both game and overlay; Escape cancels.
void CaptureKey();
bool IsCapturingKey();
// The key captured since, once. 0 while capturing or if cancelled.
uint32_t TakeCapturedKey();
std::string GetKeyName(uint32_t virtual_key);
} // namespace Input
} // namespace UI
} // namespace Luma
