#include "UI/Overlay.hpp"

#include <array>
#include <atomic>
#include <dwmapi.h>
#include <iterator>
#include <optional>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_win32.h>

#include "Compatibility/ReShade/ReShade.hpp"
#include "Hooks/InputHooks.hpp"
#include "Hooks/HookScope.hpp"
#include "Settings/Compatibility.hpp"
#include "Settings/SettingKeys.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "UI/OverlayInput.hpp"
#include "UI/Icons.hpp"
#include "UI/OverlayWindow.hpp"
#include "UI/Style.hpp"
#include "UI/Widgets.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Utils/Strings.hpp"

// Declared by ImGui's Win32 backend only in a comment, to keep <Windows.h> out of its header
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

namespace Luma {
namespace UI {
namespace {
struct Window
{
   HWND hwnd = nullptr;
   float dpi_scale = 1.f;
   bool detached = false;
};

constexpr std::array SETTINGS = {
   Settings::Setting{
      .key = Settings::Core::OVERLAY_FONT_SIZE.key,
      .label = "Font size",
      .tooltip = "Of this overlay, before the display's scaling",
      .category = "Overlay",
      .default_value = Style::Sizes::DEFAULT_FONT,
      .range = Settings::Range{8.f, 48.f},
      .format = "%.0f px",
   },
   Settings::Setting{
      .key = Settings::Core::OVERLAY_OPACITY.key,
      .label = "Background opacity",
      .tooltip = "Of this overlay's window: lower lets the game show through",
      .category = "Overlay",
      .default_value = 100.f,
      .range = Settings::Range{20.f, 100.f},
      .format = "%.0f%%",
      .live = true,
   },
   Settings::Setting{
      .key = Settings::Core::OVERLAY_HDR_PAPER_WHITE.key,
      .label = "HDR brightness",
      .tooltip = "This overlay's white on an HDR swapchain, in nits. 203 is BT.2408's reference white.",
      .category = "Overlay",
      .default_value = 203.f,
      .range = Settings::Range{80.f, 500.f},
      .format = "%.0f nits",
      .live = true,
   },
   Settings::Setting{
      .key = Settings::Core::OVERLAY_DETACHED.key,
      .label = "Detached window",
      .tooltip = "Runs the overlay in its own standalone OS window (e.g. on a second monitor) without blocking gameplay input.",
      .category = "Overlay",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .live = true,
   },
};

// Compatibility rules
constexpr std::array RULES = {
   Settings::Compatibility::Rule{.id = "overlay.detached-exclusive",
      .setting = Settings::Core::OVERLAY_DETACHED.key,
      .check = []() -> std::optional<std::string> {
         if (Settings::Get(Settings::Core::SWAPCHAIN_FULLSCREEN).value != 1)
            return std::nullopt;
         return "Needs a window or borderless fullscreen (Swapchain > Fullscreen)";
      }},
};

// Guards the window and every ImGui call. Recursive: releasing the mouse capture in ImGui's message handler sends
// WM_CAPTURECHANGED back into the window procedure.
std::recursive_mutex mutex;
// ImGui has a context exactly while this is set
std::optional<Window> window;

std::atomic<bool> open = false;
std::atomic<bool> detached_active = false;
std::atomic<bool> has_secondary_viewports = false;
HWND last_detached_hwnd = nullptr;

// Render thread only, like the settings
std::filesystem::path settings_path;
bool settings_changed = false;

void ApplyDarkTitleBar(HWND hwnd)
{
   constexpr DWORD DWMWA_USE_IMMERSIVE_DARK_MODE_ATTR = 20;
   const BOOL dark = TRUE;
   DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE_ATTR, &dark, sizeof(dark));
}

HWND SyncDetachedWindowHandle()
{
   HWND secondary = nullptr;
   bool any_secondary = false;
   if (window && window->detached && ImGui::GetCurrentContext())
   {
      const ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
      any_secondary = platform_io.Viewports.Size > 1;
      for (int i = 1; i < platform_io.Viewports.Size; i++)
      {
         const ImGuiViewport* vp = platform_io.Viewports[i];
         if (vp && vp->PlatformHandleRaw)
         {
            secondary = static_cast<HWND>(vp->PlatformHandleRaw);
            break;
         }
      }
   }
   last_detached_hwnd = secondary;
   has_secondary_viewports.store(any_secondary, std::memory_order_relaxed);
   Hooks::Input::SetDetachedWindow(secondary);
   return secondary;
}

// Secondary OS viewports are created on the presenting thread (often a dedicated RHI thread with no message loop).
// Drain pending Win32 messages for ImGui's secondary HWNDs only (never nullptr) so detached windows stay responsive.
void PumpPlatformWindowMessages()
{
   if (!window || !window->detached || !ImGui::GetCurrentContext())
      return;
   const ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
   for (int i = 1; i < platform_io.Viewports.Size; i++)
   {
      const ImGuiViewport* vp = platform_io.Viewports[i];
      const HWND hwnd = vp ? static_cast<HWND>(vp->PlatformHandleRaw) : nullptr;
      if (!hwnd || !IsWindow(hwnd))
         continue;
      MSG msg = {};
      for (int count = 0; count < 64 && PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE); count++)
      {
         TranslateMessage(&msg);
         DispatchMessageW(&msg);
      }
   }
}

void SaveSettings()
{
   settings_changed = false;
   if (!Settings::Storage::Save(settings_path))
      Log::Warning("UI: settings couldn't be saved to {}", Utils::Strings::ToUtf8(settings_path));
}

// With the lock held
void SaveLayout()
{
   size_t size = 0;
   const char* ini = ImGui::SaveIniSettingsToMemory(&size);
   Settings::Storage::SetOverlayLayout(ini && size ? std::string_view(ini, size) : std::string_view());
   ImGui::GetIO().WantSaveIniSettings = false;
   settings_changed = true;
}
} // namespace

void Initialize()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::Compatibility::Register(RULES);
}

void SaveSettingsTo(const std::filesystem::path& path)
{
   settings_path = path;
   Settings::AddChangeListener([](const Settings::Setting&, const Settings::Value&) { settings_changed = true; });
}

std::unique_lock<std::recursive_mutex> Lock()
{
   return std::unique_lock(mutex);
}

bool AttachWindow(HWND hwnd, bool detached)
{
   if (window || !hwnd)
      return false;
   ImGui::CreateContext();
   ImGuiIO& io = ImGui::GetIO();
   io.IniFilename = nullptr; // Persisted in Luma.toml instead of imgui.ini next to the game
   io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_DockingEnable;
   if (detached)
   {
      io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
      io.ConfigViewportsNoAutoMerge = true;
      io.ConfigViewportsNoTaskBarIcon = false;
      // Native WS_OVERLAPPEDWINDOW chrome: minimize, maximize, Aero Snap, and smooth DWM dragging
      io.ConfigViewportsNoDecoration = false;
      // Resize platform window on WM_DPICHANGED; Style::Apply handles font/layout DPI scaling
      io.ConfigDpiScaleViewports = true;
      // Independent top-level OS window: avoids cross-thread owner HWND coupling with the game's window
      io.ConfigViewportsNoDefaultParent = true;
   }
   if (const std::string layout = Settings::Storage::GetOverlayLayout(); !layout.empty())
      ImGui::LoadIniSettingsFromMemory(layout.data(), layout.size());
   Fonts::Load();
   ImGui_ImplWin32_Init(hwnd);
   window = Window{hwnd, ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd), detached};
   detached_active.store(detached, std::memory_order_relaxed);
   Hooks::Input::SetDetached(detached);
   Input::Attach(hwnd);
   return true;
}

void DetachWindow()
{
   if (!window)
      return;
   if (ImGui::GetCurrentContext() && ImGui::GetIO().WantSaveIniSettings)
      SaveLayout();
   ImGui_ImplWin32_Shutdown();
   ImGui::DestroyContext();
   Input::Detach(window->hwnd);
   window.reset();
   last_detached_hwnd = nullptr;
   detached_active.store(false, std::memory_order_relaxed);
   has_secondary_viewports.store(false, std::memory_order_relaxed);
   Hooks::Input::SetDetached(false);
}

bool BeginPresent()
{
   // Toasts are drawn while the overlay is closed too; keep running until any detached OS window is cleaned up
   if (open || Notifications::HasToasts() || has_secondary_viewports.load(std::memory_order_relaxed))
      return true;
   if (settings_changed)
      SaveSettings();
   return false;
}

void BuildFrame(Extent extent, Api api)
{
   PumpPlatformWindowMessages();
   ImGui_ImplWin32_NewFrame();
   ImGuiIO& io = ImGui::GetIO();
   // The back buffer may not have the window's size (stretched by DXGI): ImGui works in window coordinates
   if (io.DisplaySize.x > 0.f && io.DisplaySize.y > 0.f)
      io.DisplayFramebufferScale = ImVec2(float(extent.width) / io.DisplaySize.x, float(extent.height) / io.DisplaySize.y);
   // Games often hide the cursor on the main window; detached OS windows always have the native hardware cursor
   io.MouseDrawCursor = open && !window->detached;
   // Follow the detached window's current monitor DPI when dragged across monitors
   const float dpi_scale = (window->detached && last_detached_hwnd && IsWindow(last_detached_hwnd))
      ? ImGui_ImplWin32_GetDpiScaleForHwnd(last_detached_hwnd)
      : window->dpi_scale;
   Style::Apply(Settings::Get(Settings::Core::OVERLAY_FONT_SIZE), dpi_scale, Settings::Get(Settings::Core::OVERLAY_OPACITY) / 100.f);
   ImGui::NewFrame();
   if (open)
      DrawWindow(api);
   Widgets::DrawToasts();
   ImGui::Render();
}

void RenderPlatformWindows()
{
   if (!window || !window->detached || !ImGui::GetCurrentContext())
      return;
   if (!(ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable))
      return;
   const HWND previous_hwnd = last_detached_hwnd;
   ImGui::UpdatePlatformWindows();
   ImGui::RenderPlatformWindowsDefault();
   const HWND current_hwnd = SyncDetachedWindowHandle();
   if (current_hwnd != previous_hwnd)
   {
      if (current_hwnd)
      {
         ApplyDarkTitleBar(current_hwnd);
         BringWindowToTop(current_hwnd);
         SetForegroundWindow(current_hwnd);
         SetFocus(current_hwnd);
         Log::Info("UI: detached OS window created");
      }
      else
      {
         Log::Info("UI: detached OS window destroyed");
      }
   }
}

void EndFrame()
{
   if (!ImGui::GetCurrentContext())
      return;
   if (ImGui::GetIO().WantSaveIniSettings && !ImGui::IsAnyItemActive() && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
      SaveLayout();
   // Saved once an edit is done (not on every step of a slider drag)
   if (settings_changed && !ImGui::IsAnyItemActive())
      SaveSettings();
}

void OnWindowMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
   // ImGui reads modifier keys, which the input hooks would hide from it
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(mutex);
   if (window)
      ImGui_ImplWin32_WndProcHandler(hwnd, message, wparam, lparam);
}

void OnRawMouse(USHORT button_flags, USHORT button_data)
{
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(mutex);
   if (!window || button_flags == 0)
      return;

   struct ButtonFlags
   {
      USHORT down;
      USHORT up;
   };

   // In ImGui's order: left, right, middle, X1, X2
   ButtonFlags buttons[] = {
      {RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP},
      {RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP},
      {RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP},
      {RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP},
      {RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP},
   };
   // Raw input has the physical buttons: the legacy messages (the backend's) swap them for left-handed users
   if (GetSystemMetrics(SM_SWAPBUTTON))
      std::swap(buttons[0], buttons[1]);
   ImGuiIO& io = ImGui::GetIO();
   for (int i = 0; i < int(std::size(buttons)); i++)
   {
      if (button_flags & buttons[i].down)
         io.AddMouseButtonEvent(i, true);
      if (button_flags & buttons[i].up)
         io.AddMouseButtonEvent(i, false);
   }
   // As the backend does for "WM_MOUSEWHEEL" and "WM_MOUSEHWHEEL"
   const float wheel = float(SHORT(button_data)) / float(WHEEL_DELTA);
   if (button_flags & RI_MOUSE_WHEEL)
      io.AddMouseWheelEvent(0.f, wheel);
   if (button_flags & RI_MOUSE_HWHEEL)
      io.AddMouseWheelEvent(-wheel, 0.f);
}

bool IsOpen()
{
   return open;
}

bool IsDetached()
{
   return detached_active.load(std::memory_order_relaxed);
}

void SetOpen(bool value)
{
   // One overlay open at a time, ReShade's or Luma's
   if (value && !open && ReShade::IsOverlayOpen())
   {
      Log::Info("UI: overlay kept closed, ReShade's is open");
      return;
   }
   if (open.exchange(value) == value)
      return;
   Log::Info("UI: overlay {}", value ? "opened" : "closed");
   Hooks::Input::OnOpenChanged(value);
   if (value)
      return;
   // ImGui stops getting messages, so keys held now would stay down for it
   std::scoped_lock lock(mutex);
   if (window)
   {
      ImGui::GetIO().ClearInputKeys();
      ImGui::GetIO().ClearInputMouse();
   }
}

void ResetLayout()
{
   std::scoped_lock lock(mutex);
   Settings::Storage::SetOverlayLayout({});
   if (window && ImGui::GetCurrentContext())
   {
      ImGui::ClearIniSettings();
      ImGui::GetIO().WantSaveIniSettings = false;
   }
   RequestResetWindowLayout();
   settings_changed = true;
}
} // namespace UI
} // namespace Luma
