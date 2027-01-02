#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Display {
namespace Keys {

// Zero in TOML follows the current display.
inline constexpr Settings::Id<float> PEAK_WHITE = {"Luma.Display.PeakWhite"};

// What the real swapchain presents (Display::Swapchain::OutputMode, Auto first): applied at the next present
inline constexpr Settings::Id<int32_t> OUTPUT_MODE = {"Luma.Display.OutputMode"};

// Shader-driven HDR vs SDR mode on an HDR swapchain (0 HDR, 1 SDR): live, without resizing the swapchain
inline constexpr Settings::Id<int32_t> DISPLAY_MODE = {"Luma.Display.Mode"};

inline constexpr Settings::Id<bool> LINK_OS_WHITE_LEVEL = {"Luma.Display.LinkOsWhiteLevel"};

inline constexpr Settings::Id<float> PAPER_WHITE = {"Luma.Display.PaperWhite"};

inline constexpr Settings::Id<float> UI_PAPER_WHITE = {"Luma.Display.UIPaperWhite"};

inline constexpr Settings::Id<int32_t> COMPOSITION_GAMMA_CORRECTION = {"Luma.Display.GammaCorrectionType"};

inline constexpr Settings::Id<int32_t> COMPOSITION_POST_PROCESS_SPACE = {"Development.Composition.PostProcessSpaceType"};

inline constexpr Settings::Id<bool> COMPOSITION_EARLY_DISPLAY_ENCODING = {"Development.Composition.EarlyDisplayEncoding"};

inline constexpr Settings::Id<int32_t> COMPOSITION_VANILLA_ENCODING = {"Development.Composition.VanillaEncodingType"};

inline constexpr Settings::Id<int32_t> COMPOSITION_GAMUT_MAPPING = {"Development.Composition.GamutMappingType"};

inline constexpr Settings::Id<int32_t> COMPOSITION_UI_DRAW_TYPE = {"Development.Composition.UIDrawType"};

inline constexpr Settings::Id<bool> COMPOSITION_TEST_2X_ZOOM = {"Development.Composition.Test2xZoom"};

inline constexpr Settings::Id<int32_t> COMPOSITION_SPLIT_VIEW_MODE = {"Development.Composition.SplitViewMode"};

inline constexpr Settings::Id<bool> COMPOSITION_SPLIT_VIEW_NATIVE = {"Development.Composition.SplitViewNativeImpl"};

// Development builds: display composition's stage bypasses (Display::Composition::Stage, in its order)
inline constexpr std::array<Settings::Id<bool>, 6> COMPOSITION_STAGES = {{
   {"Development.Composition.StageDecode"},
   {"Development.Composition.StageUI"},
   {"Development.Composition.StageGammaCorrection"},
   {"Development.Composition.StageGamutMapping"},
   {"Development.Composition.StageScale"},
   {"Development.Composition.StageDevelopmentViews"},
}};

// Development builds: the game is told the display is SDR and doesn't support HDR (Display::Spoofing)
inline constexpr Settings::Id<bool> SPOOF_SDR_DISPLAY = {"Luma.Display.SpoofSdrDisplay"};

// HDR10 metadata (the display's peak) on an HDR10 swapchain
inline constexpr Settings::Id<bool> HDR_METADATA = {"Luma.Display.HdrMetadata"};

// Focus-loss messages hidden from the game's window so Alt-Tab doesn't pause it
inline constexpr Settings::Id<bool> SUPPRESS_FOCUS_LOSS = {"Luma.Display.SuppressFocusLoss"};

// Process-level Per-Monitor V2 DPI awareness so Windows does not scale the game window
inline constexpr Settings::Id<bool> SWAPCHAIN_FORCE_DPI_AWARE = {"Luma.Swapchain.ForceDpiAware"};

// Test builds: Display::Swapchain::Mode (the game's choice first), from the game's next swapchain
inline constexpr Settings::Id<int32_t> SWAPCHAIN_MODE = {"Luma.Swapchain.Mode"};

// Test builds: the real swapchain uses the flip model (HDR needs it), from the game's next swapchain
inline constexpr Settings::Id<bool> SWAPCHAIN_FLIP_MODEL = {"Luma.Swapchain.FlipModel"};

// Test builds: tearing allowed (VRR, uncapped frame rates in a window), from the game's next swapchain
inline constexpr Settings::Id<bool> SWAPCHAIN_TEARING = {"Luma.Swapchain.Tearing"};

// Test builds: the game gets a proxy of the swapchain (Hooks::SwapchainProxy), from the game's next swapchain
inline constexpr Settings::Id<bool> SWAPCHAIN_WRAP = {"Luma.Swapchain.Wrap"};

inline constexpr Settings::Id<bool> SWAPCHAIN_COMPATIBILITY_MODE = {"Luma.Swapchain.CompatibilityMode"};

// Test builds: exclusive fullscreen replaced by a borderless window (the game's choice first)
inline constexpr Settings::Id<int32_t> SWAPCHAIN_FULLSCREEN = {"Luma.Swapchain.Fullscreen"};

// Development builds: what the Auto output mode follows (Display::Swapchain::AutoSource, the game's choice first)
inline constexpr Settings::Id<int32_t> SWAPCHAIN_AUTO_SOURCE = {"Development.Swapchain.AutoSource"};

// Development builds: the real swapchain's size over the game's (composition scales), from the game's next swapchain or resize
inline constexpr Settings::Id<float> SWAPCHAIN_SCALE = {"Development.Swapchain.Scale"};
} // namespace Keys
} // namespace Display
} // namespace Luma
