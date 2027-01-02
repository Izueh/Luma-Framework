#pragma once

#include <array>
#include <optional>

#include <d3d11_4.h>
#include <wrl/client.h>

#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceUpgrades.hpp"

namespace Luma {
namespace Resources {
namespace Mirrors {
namespace D3D11 {
namespace Internal {

using OwnedResource = Microsoft::WRL::ComPtr<ID3D11Resource>;
using ResourceMirrorState = MirrorState<ID3D11Resource, OwnedResource>;
using ResourceScaledMirrorState = ScaledMirrorState<ID3D11Resource, OwnedResource>;

struct ContextChainState
{
   std::array<bool, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> ps_srvs_upgraded = {};
   std::array<bool, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> cs_srvs_upgraded = {};
   std::array<bool, D3D11_1_UAV_SLOT_COUNT> ps_uavs_upgraded = {};
   std::array<bool, D3D11_1_UAV_SLOT_COUNT> cs_uavs_upgraded = {};
   bool any_ps_srvs_upgraded = false;
   bool any_cs_srvs_upgraded = false;
   bool any_ps_uavs_upgraded = false;
   bool any_cs_uavs_upgraded = false;
   ContextScalingSnapshot scaling = {};
   // The scaling window the targets were swapped in, and the scale of the mirrors bound
   uint64_t target_window = 0;
   Math::float2 target_scale = {1.f, 1.f};
   uint64_t unordered_access_window = 0;
   // The game's, while scaled targets are bound without it
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> detached_depth;
};

std::optional<Upgrade::TextureInfo> DescribeResource(ID3D11Resource* resource);
Upgrade::FrameState GetFrameState(ID3D11Device* device);
// Into the scaled slot when resized, reusing the mirror kept there: its content isn't live until marked as written
bool MaterializeChainMirror(ID3D11Device* device, ID3D11Resource* resource, const Upgrade::TextureInfo& original_info, const Upgrade::TextureInfo& mirror_info,
   Chains::Origin origin);
// Deferred contexts only use the mirrors that exist, any other is made at the next present. False: there's none yet.
bool RequestChainMirror(ID3D11DeviceContext* context, ID3D11Device* device, ID3D11Resource* resource, const Upgrade::TextureInfo& original_info,
   const Upgrade::TextureInfo& mirror_info, Chains::Origin origin);
void TryPropagateDirectChain(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source);
bool ConvertingCopy(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source);
// Whether or not its content is live
ID3D11RenderTargetView* FindScaledMirrorView(ID3D11RenderTargetView* view);
ID3D11UnorderedAccessView* FindScaledMirrorView(ID3D11UnorderedAccessView* view);
// Never the scaled one
ID3D11RenderTargetView* FindUnscaledMirrorView(ID3D11RenderTargetView* view);
} // namespace Internal
} // namespace D3D11
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
