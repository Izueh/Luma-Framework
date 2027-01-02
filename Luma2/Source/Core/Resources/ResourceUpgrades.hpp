#pragma once

#include <cstdint>
#include <optional>
#include <tuple>
#include <vector>

#include "Common/Math.hpp"
#include "Resources/Resources.hpp"

namespace Luma {
namespace Resources {
namespace Upgrade {

enum class Dimension : uint8_t
{
   Texture1D,
   Texture2D,
   Texture3D,
};

struct TextureInfo
{
   Dimension dimension = Dimension::Texture2D;
   uint32_t width = 1;
   uint32_t height = 1;
   uint32_t depth_or_layers = 1;
   uint32_t levels = 1;
   uint32_t samples = 1;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   bool render_target = false;
   bool unordered_access = false;
   bool depth_stencil = false;
   bool shader_resource = false;
   bool cube = false;
   bool gpu_only = true;

   bool operator==(const TextureInfo&) const = default;
};

struct FrameState
{
   Math::uint2 render = {1, 1};
   Math::uint2 output = {1, 1};
   Math::uint2 display = {1, 1};
};

struct UpgradeOptions
{
   // CPU data at creation: such a shader resource is never a writable one
   bool has_initial_data = false;
   // GPU-only shader resources without initial data are upgraded too (while chain upgrades are active)
   bool allow_writable_sr = false;
   // Explicit shader outputs bypass format lists and size filters
   bool force_format = false;
   // A mirror whatever the rules' method: Luma's own mirrors, and textures that couldn't be upgraded in place
   bool mirror = false;
};

// What a texture the rules upgrade becomes
struct UpgradeInfo
{
   TextureInfo game;
   // In place: mips as a count (not 0), and a typed game format kept typed (views without a desc use it)
   TextureInfo upgraded;
   // In place (when the rules ask for it) only where the game's own views keep working: the same samples and layers, no fewer mips
   Method method = Method::Mirror;
   // By a rule's custom dimensions
   bool resized = false;
};

enum class ViewKind : uint8_t
{
   ShaderResource,
   RenderTarget,
   UnorderedAccess,
   DepthStencil,
};

const Rules& GetRules();
bool IsNeeded();
// None: the rules leave the texture as the game asked
std::optional<UpgradeInfo> GetUpgradeInfo(const TextureInfo& game, const FrameState& state, const UpgradeOptions& options = {});
uint32_t GetMipSize(uint32_t size, uint32_t level);
// The format of the mirror's view for a game's view of the original. An unknown view format
// (the resource's default view) stays unknown.
DXGI_FORMAT GetBestViewFormat(DXGI_FORMAT view_format, ViewKind kind, DXGI_FORMAT original_format, DXGI_FORMAT mirror_format);
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
