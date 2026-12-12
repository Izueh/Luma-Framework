#pragma once

#include <cstdint>
#include <optional>

#include "Common/Math.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/Resources.hpp"
#include "Utils/Hash.hpp"
#include "Display/Display.hpp"

namespace Luma {
namespace Display {
namespace Composition {
inline constexpr uint64_t VERTEX_SHADER = "Luma_Copy_VS"_h;
inline constexpr uint64_t PIXEL_SHADER = "Luma_DisplayComposition"_h;

enum class Encoding : uint32_t
{
   Linear, // scRGB
   Pq, // HDR10
   Srgb, // SDR on an 8 or 10 bit buffer (gamma 2.2 encoded)
};

struct Inputs
{
   Encoding encoding = Encoding::Linear;
   // The game asked for a linear back buffer (float or sRGB)
   bool game_linear = false;
   // The game set an HDR10 PQ color space on its swapchain
   bool game_pq = false;
   // Mirror: composition is the only writer of the real buffer, it always runs
   bool always = false;
   // Native: the real buffer is the game's own, nothing is composed
   bool off = false;
   // Active development debug-draw view requires composition
   bool debug_draw_active = false;
   // The game's image over the real buffer's size
   Math::float2 source_scale = {1.f, 1.f};
};

struct Pass
{
   Resources::Database::CustomData custom;
   CB::LumaCompositionData data = {};
};

// Each composition stage can be toggled off independently in Development and becomes an identity when off.
// The output encode is always the final step. Bits match STAGE_* in Luma_DisplayComposition.hlsl.
enum class Stage : uint32_t
{
   Decode, // The game's encoding to linear
   UI, // UI composite and its paper white
   GammaCorrection,
   GamutMapping,
   Scale, // From the game's size to the real buffer's
   DevelopmentViews, // Debug draw, SDR/HDR split, 2x zoom
   Count,
};

// Init only (Game::SetOptions)
void SetOptions(const Options& options);
const Options& GetOptions();
// Registers the composition settings before Game::Init so the game can override defaults
void RegisterSettings();
// Registers the "LumaComposition" cbuffer database entry after Game::Init
void RegisterResources();
// Presenting thread: what this present's composition does, empty when nothing would change the image (in place only) or composition is off
std::optional<Pass> Plan(const Inputs& inputs);
// Presenting thread, before drawing `pass`: what its cbuffer is written with
void SetCurrent(const Pass& pass);
// The pass a frame generation hudless image ("fg_hudless", drawn like the game's image without its UI) is composed with: `pass` without
// the UI and the development views, so it matches the image FG interpolates everywhere but the UI
Pass MakeHudlessPass(const Pass& pass);
} // namespace Composition
} // namespace Display
} // namespace Luma
