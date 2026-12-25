#pragma once

#include <Windows.h>

namespace Luma {
namespace System {
namespace Window {

void EnablePerMonitorDpiAwareness();
// Borderless and centered on its monitor, shrunk to it if bigger: in place of exclusive fullscreen. Doesn't wait for the window's thread.
void MakeBorderless(HWND window);
void RestoreBorderless(HWND window);
// Hides WM_KILLFOCUS, WM_ACTIVATE (WA_INACTIVE), and WM_ACTIVATEAPP (FALSE) from `window` (and any previously tracked
// swapchain window) while enabled, so Alt-Tabbing doesn't pause the game. Live: can be toggled at runtime without resetting.
void SetFocusLossSuppression(HWND window, bool enabled);
void SetFocusLossSuppression(bool enabled);
} // namespace Window
} // namespace System
} // namespace Luma
