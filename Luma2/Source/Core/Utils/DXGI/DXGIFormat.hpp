#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include <dxgiformat.h>

namespace Luma {
namespace Utils {
namespace Format {
namespace DXGI {

enum class Encoding : uint8_t
{
   Typeless,
   Unorm,
   UnormSrgb,
   Snorm,
   Uint,
   Sint,
   UFloat,
   SFloat,
   Other,
};

// Tightly packed R16G16B16A16_FLOAT for an upgraded texture's mirror, from 8 bit RGBA and BGRA, R10G10B10A2_UNORM and R11G11B10_FLOAT. Empty for a format it can't convert.
struct Converted
{
   std::vector<std::byte> bytes;
   uint32_t row_pitch = 0;
   uint32_t depth_pitch = 0;
};

bool IsBlockCompressed(DXGI_FORMAT format);
// Block compressed and planar formats: averaged over the block or planes. 0 for UNKNOWN.
uint32_t GetBitsPerPixel(DXGI_FORMAT format);
// Fully typeless only: the depth stencil read formats (R24_UNORM_X8_TYPELESS) aren't.
bool IsTypeless(DXGI_FORMAT format);
// Also recognizes R24G8_TYPELESS and R32G8X24_TYPELESS resources.
bool IsDepthStencil(DXGI_FORMAT format);
// UNKNOWN for a format without a typeless family (R11G11B10_FLOAT).
DXGI_FORMAT GetTypeless(DXGI_FORMAT format);
Encoding GetEncoding(DXGI_FORMAT format);
// UNKNOWN (or `typeless_format` when `!unknown_on_failure`) when the family has no such encoding. Not for depth formats.
DXGI_FORMAT GetTyped(DXGI_FORMAT typeless_format, Encoding encoding, bool unknown_on_failure = false);
// The target's format family with the source's encoding.
DXGI_FORMAT GetRemapped(DXGI_FORMAT source_format, DXGI_FORMAT target_format);
// Typeless inputs choose a non-sRGB view; depth/stencil chooses a depth-readable view. Other typed inputs are unchanged.
DXGI_FORMAT GetDefaultTyped(DXGI_FORMAT format);
// R24G8_TYPELESS -> R24_UNORM_X8_TYPELESS (X24_TYPELESS_G8_UINT)
DXGI_FORMAT GetDepthReadFormat(DXGI_FORMAT format, bool stencil);
// What CopyResource and CopySubresourceRegion accept together: the same family, or two 8 bit RGBA/BGRA ones. Formats without a family match only when equal.
bool AreCopyCompatible(DXGI_FORMAT a, DXGI_FORMAT b);
bool IsInteger(DXGI_FORMAT format);
bool IsRgba(DXGI_FORMAT format, bool include_rgb = true);

// Input pitches are bytes between rows and slices; output is tightly packed. Empty for unsupported formats.
std::optional<Converted> ConvertToRgba16Float(const void* data, uint32_t row_pitch, uint32_t depth_pitch, DXGI_FORMAT from, uint32_t width, uint32_t height,
   uint32_t depth);
} // namespace DXGI
} // namespace Format
} // namespace Utils
} // namespace Luma
