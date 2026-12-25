#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>

#include <Windows.h>

#include "Common/Api.hpp"

namespace Luma {

struct DeviceData;

namespace UI {

struct Extent
{
   uint32_t width = 0;
   uint32_t height = 0;
};

// Once at startup, before saved settings are loaded.
void Initialize();
// Once after settings load; subsequent edits are saved to this path.
void SaveSettingsTo(const std::filesystem::path& path);

// For the presentation that draws the overlay (UI::DXGI): the lock every ImGui call takes, and one ImGui context for the window
[[nodiscard]] std::unique_lock<std::recursive_mutex> Lock();
// With the lock held. False if another window has the context.
bool AttachWindow(HWND hwnd, bool detached = false);
// With the UI lock held.
void DetachWindow();
// Presenting thread, before drawing; false if closed with no toasts or secondary viewports.
bool BeginPresent();
// With the UI lock held, between renderer NewFrame and Render; device_data supplies game overlay events.
void BuildFrame(Extent extent, Api api, DeviceData* device_data);
// With the UI lock held, during renderer Render.
void RenderPlatformWindows();
// With the UI lock held, after drawing; saves layout/settings once editing finishes.
void EndFrame();

// Window thread.
void OnWindowMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
// The mouse's clicks and wheel from raw input ("usButtonFlags" and "usButtonData"), which the backend ignores
void OnRawMouse(USHORT button_flags, USHORT button_data);

bool IsOpen();
bool IsDetached();
void SetOpen(bool open);
void ResetLayout();
} // namespace UI
} // namespace Luma
