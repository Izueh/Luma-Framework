#pragma once

#include <cstdint>
#include <string_view>

#include "Display/Display.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {

// Init only (Game::SetOptions)
void SetOptions(const Options& options);
const Options& GetOptions();
void Register();
void ApplyLaunchSettings();
bool IsSupported();

Mode GetMode();
// Luma picks the real buffers' format, color space and output mode, and composition writes them: all but Native, where they're the game's
bool ManagesOutput(Mode mode);
bool UsesFlipModel();
bool AllowsTearing();
// The game gets a proxy of the swapchain (Luma.Swapchain.Wrap, Test builds): Luma presents before every other tool's Present hook
bool Wraps();
bool IsCompatibilityMode();
bool ForcesDpiAwareness();
bool IsBorderless();
// Focus-loss window messages hidden from the game's window so Alt-Tab doesn't pause it
bool SuppressesFocusLoss();
bool SetsHdrMetadata();
// The real buffers' size over the game's: 1 but in Development (Development.Swapchain.Scale)
float GetScale();
AutoSource GetAutoSource();

// The output mode the user picked, else Auto's: the game's HDR one when the display has HDR on, or with AutoSource::Game when the game
// asked for an HDR swapchain (`game_hdr`) and SDR when it asked for SDR. SDR when the display has HDR off, or without the flip model.
OutputMode GetOutputMode(bool display_hdr, bool game_hdr);
// HDR10 or scRGB picked, or Auto following a game that asked for HDR: Windows HDR is turned on for it
bool RequestsHdr(bool game_hdr);

std::string_view GetName(Mode mode);
std::string_view GetName(OutputMode mode);
} // namespace Swapchain
} // namespace Display
} // namespace Luma
