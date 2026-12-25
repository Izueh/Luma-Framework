#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace UI {
namespace Keys {

inline constexpr Settings::Id<Settings::Key> OVERLAY_KEY = {"Luma.Overlay.Key"};

inline constexpr Settings::Id<float> OVERLAY_FONT_SIZE = {"Luma.Overlay.FontSize"};

// Of the overlay's window background, in percent
inline constexpr Settings::Id<float> OVERLAY_OPACITY = {"Luma.Overlay.Opacity"};

// The overlay's white on an HDR swapchain, in nits
inline constexpr Settings::Id<float> OVERLAY_HDR_PAPER_WHITE = {"Luma.Overlay.HdrPaperWhite"};

// Development builds: overlay runs in its own standalone OS window instead of inside the game window
inline constexpr Settings::Id<bool> OVERLAY_DETACHED = {"Luma.Overlay.Detached"};
} // namespace Keys
} // namespace UI
} // namespace Luma
