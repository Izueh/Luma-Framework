#pragma once

#include <cstdint>
#include <optional>

#include <d3dcommon.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <imgui.h>

// ImGui's colors are sRGB-encoded (gamma 2.2) for an SDR buffer. On an HDR one they are linearized, scaled to the overlay's paper white and encoded for its color space in the pixel shader.
namespace Luma {
namespace UI {
namespace Encoding {

enum class Kind : uint8_t
{
   Sdr, // As ImGui writes it
   ScRgb, // Linear BT.709, 1 is 80 nits
   Pq, // PQ BT.2020 (HDR10)
};

struct Output
{
   Kind kind = Kind::Sdr;
   float paper_white = 203.f; // Nits
};

// Bound at b1 on D3D11; root constants on D3D12.
struct Constants
{
   uint32_t kind = 0; // Kind
   float paper_white = 0.f;
   uint32_t padding[2] = {};
};

inline constexpr uint32_t CONSTANTS_REGISTER = 1;

// The color space the game set wins: PQ in any format (FP16 can hold it), scRGB only for FP16. Without one, FP16 is scRGB (DXGI's
// default for it) and anything else is SDR, 10 bit buffers included.
Kind GetKind(DXGI_FORMAT format, std::optional<DXGI_COLOR_SPACE_TYPE> color_space);

Constants GetConstants(const Output& output);

// Null on compilation failure; output kind and paper white are runtime constants.
Microsoft::WRL::ComPtr<ID3DBlob> CompilePixelShader(const char* target);

// Puts `callback` first in every draw list so the backend calls it after setting its state up
void InsertCallback(ImDrawData* data, ImDrawCallback callback);
} // namespace Encoding
} // namespace UI
} // namespace Luma
