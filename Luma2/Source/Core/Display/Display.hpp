#pragma once

#include <cstdint>

namespace Luma {
namespace Display {
namespace DisplayMode {

// Any thread; applied next present to image mode/white levels, leaving the output mode unchanged.
void SetGameHdr(bool hdr);
} // namespace DisplayMode
} // namespace Display
} // namespace Luma

namespace Luma {
namespace Display {
namespace Swapchain {

enum class Mode : uint8_t
{
   Mirror, // The game draws to Luma's textures in its own size and format; composition alone writes the real buffers, so the output mode changes at any present
   InPlace, // The game draws to the real buffers in the output mode's format and composition reads a copy; the output mode changes at the game's next resize
   Native, // InPlace's presentation (flip model, tearing, borderless) with the game's (or a tool's above Luma) format and color space; nothing composed, only the overlay drawn
};

enum class OutputMode : uint8_t
{
   Sdr, // 8 bit (10 if the game asked for it), sRGB encoded
   Hdr10, // R10G10B10A2, PQ BT.2020
   ScRgb, // R16G16B16A16_FLOAT, linear BT.709
};

// What the Auto output mode follows
enum class AutoSource : uint8_t
{
   Display, // HDR when Windows has it on for the display
   Game, // The game's swapchain: HDR (turning Windows HDR on) when the game asks for an HDR one, SDR when it asks for SDR. For games with their own HDR option.
};

// Game::Options::swapchain: fixed for the process
struct Options
{
   // InPlace for a game where Mirror isn't verified yet, Native for a mod that leaves HDR to a ReShade add-on
   Mode mode = Mode::Mirror;
   // What HDR presents as unless the user picks
   OutputMode hdr_output = OutputMode::Hdr10;
   // What Auto follows (Development.Swapchain.AutoSource overrides it in Development builds)
   AutoSource auto_source = AutoSource::Display;
   // The game's exclusive fullscreen becomes a borderless window
   bool borderless = true;
   bool force_dpi_aware = false;
};
} // namespace Swapchain
} // namespace Display
} // namespace Luma

namespace Luma {
namespace Display {
namespace Composition {

struct Options
{
   int32_t post_process_space = 0; // 0 Gamma, 1 Linear, 2 Linear until UI, 3 PQ
   bool early_display_encoding = false;
   int32_t vanilla_encoding = 0; // 0 sRGB, 1 Gamma 2.2
   int32_t gamma_correction = 1; // 0 sRGB, 1 Gamma 2.2, 2..4 hybrid modes
   int32_t gamut_mapping = 0; // 0 None, 1 Auto, 2 SDR BT.709, 3 HDR BT.2020
   int32_t ui_draw_type = 0; // 0 Raw, 1 Direct Custom, 2 Direct Inverse, 3 Separate
};
} // namespace Composition
} // namespace Display
} // namespace Luma
