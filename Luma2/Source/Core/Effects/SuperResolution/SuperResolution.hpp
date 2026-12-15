#pragma once

#include <cstdint>
#include <optional>

#include "Common/Math.hpp"

struct ID3D11DeviceContext;
struct ID3D12GraphicsCommandList;

namespace Luma {
namespace Effects {
namespace SR {
// Matches CB::LumaGlobalSettings::SRType in shaders (do not reorder)
enum class Type : int32_t
{
   None = -1,
   Dlss = 0,
   Fsr3 = 1,
   Fsr4 = 2,
   XeSS = 3,
   Count = 4,
};

struct Options
{
   bool enable = false;
   bool hdr = true;
   bool inverted_depth = false;
   bool mvs_jittered = false;
   bool auto_exposure = false;
   float mvs_x_scale = 1.f;
   float mvs_y_scale = 1.f;
   bool firefly_swatter = false;
};

struct DrawOverrides
{
   std::optional<Math::uint2> output_size;
   std::optional<Math::uint2> render_size;
   std::optional<Math::uint2> settings_render_size; // Midpoint render size for DRS
   std::optional<bool> dynamic_resolution;
   std::optional<bool> reset;
   std::optional<float> pre_exposure;
   std::optional<float> user_sharpness;
   std::optional<bool> auto_exposure;
};

// Whether SR replaces the game's TAA now (a game's settings hide what it makes useless, such as its own sharpening)
bool IsActive();

// At the game's TAA draw, once it tagged the Scene and Sr inputs: FG copies the scene's depth and motion vectors (when it runs), then SR
// replaces the draw (true) when it's active, with the device's camera and resolutions. The state it changes is restored.
bool Draw(ID3D11DeviceContext* context, const DrawOverrides& overrides = {});
bool Draw(ID3D12GraphicsCommandList* command_list, const DrawOverrides& overrides = {});
} // namespace SR
} // namespace Effects
} // namespace Luma
