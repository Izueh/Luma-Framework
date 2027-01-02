#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <d3d11_4.h>

#include "Common/Math.hpp"
#include "Common/ShaderStage.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceUpgrades.hpp"

namespace Luma {
namespace Resources {
namespace Mirrors {

// GetDesc: the game's desc of a texture upgraded in place, when the rules spoof it
void SpoofDesc(ID3D11Resource* texture, D3D11_TEXTURE1D_DESC& desc);
void SpoofDesc(ID3D11Resource* texture, D3D11_TEXTURE2D_DESC& desc);
void SpoofDesc(ID3D11Resource* texture, D3D11_TEXTURE2D_DESC1& desc);
void SpoofDesc(ID3D11Resource* texture, D3D11_TEXTURE3D_DESC& desc);
void SpoofDesc(ID3D11Resource* texture, D3D11_TEXTURE3D_DESC1& desc);
// What the game asked for and what the texture became, none if it isn't upgraded
std::optional<Upgrade::UpgradeInfo> FindUpgrade(ID3D11Resource* resource);
// Borrowed pointers; mirrors live with their original resources. The scaled one while its content is live (in the scaling window that
// wrote it, on its thread), else the one bound at any time.
ID3D11Resource* FindMirror(ID3D11Resource* resource);
ID3D11Resource* FindOriginal(ID3D11Resource* mirror);
ID3D11Resource* GetEffectiveResource(ID3D11Resource* resource);
DXGI_FORMAT FindBufferFormat(ID3D11Resource* resource);
// Of a mirror, or of the one in use for an original
std::optional<MirrorSummary> FindMirrorSummary(ID3D11Resource* resource);
// Presenting thread, inside a Luma scope: creates mirrors queued by deferred contexts.
void FlushFrame(ID3D11Device* device);
void InvalidateScaledMirrors(ID3D11Device* device);
// For a replacement that only knows it can seed scaling after running (e.g. SR with a native MRT fallback).
// Opens the scaling window and returns the borrowed scaled view to write, leaving the native render targets bound.
ID3D11RenderTargetView* SeedScaledTarget(ID3D11Device* device, ID3D11RenderTargetView* target, uint32_t shader_hash);
void ReleaseDeviceObjects(ID3D11Device* device);

void BindViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports);
void BindScissorRects(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects);
void PrepareDrawOrDispatch(ID3D11DeviceContext* context, bool is_dispatch);
void FinishDrawOrDispatch(ID3D11DeviceContext* context, bool is_dispatch);

namespace D3D11 {

struct ContextScalingSnapshot
{
   bool viewports_scaled = false;
   Math::float2 viewport_scale = {1.f, 1.f}; // While viewports_scaled
   bool scissors_scaled = false;
   Math::float2 scissor_scale = {1.f, 1.f}; // While scissors_scaled
   UINT game_viewport_count = 0;
   std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> game_viewports = {};
   UINT game_scissor_count = 0;
   std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> game_scissors = {};
   bool chain_seed = false;
   bool chain_propagated = false;
   bool cross_thread_overlap = false;
};

// Before the game's texture creation: a texture the rules upgrade in place gets its desc upgraded and its initial data converted (a
// resized one then gets its draws' viewports and scissors, copies, clears and uploads rescaled). True: upgraded in place.
bool PrepareTexture(ID3D11Device* device, D3D11_TEXTURE1D_DESC& desc, const D3D11_SUBRESOURCE_DATA*& initial_data);
bool PrepareTexture(ID3D11Device* device, D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*& initial_data);
bool PrepareTexture(ID3D11Device* device, D3D11_TEXTURE3D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*& initial_data);
// After it: the texture prepared on this thread is marked as upgraded in place, any other gets a mirror when the rules match it
void UpgradeTexture(ID3D11Device* device, const D3D11_TEXTURE1D_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture1D* texture);
void UpgradeTexture(ID3D11Device* device, const D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture2D* texture);
void UpgradeTexture(ID3D11Device* device, const D3D11_TEXTURE3D_DESC1& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture3D* texture);
// The desc the game's events see: what it asked for
void WriteGameDesc(ID3D11Resource* texture, D3D11_TEXTURE2D_DESC1& desc);

// Before the game's view creation: a view of a texture upgraded in place gets the texture's format
void PrepareView(ID3D11Resource* resource, std::optional<D3D11_SHADER_RESOURCE_VIEW_DESC1>& desc);
void PrepareView(ID3D11Resource* resource, std::optional<D3D11_RENDER_TARGET_VIEW_DESC1>& desc);
void PrepareView(ID3D11Resource* resource, std::optional<D3D11_UNORDERED_ACCESS_VIEW_DESC1>& desc);
void PrepareView(ID3D11Resource* resource, std::optional<D3D11_DEPTH_STENCIL_VIEW_DESC>& desc);
// After it: a mirrored texture's view gets the same view of the mirror (a null desc is the game's null one). The desc the game's events
// see, with the format the game asked for (in `game_desc` when it differs).
const D3D11_SHADER_RESOURCE_VIEW_DESC1* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc, ID3D11ShaderResourceView* view, D3D11_SHADER_RESOURCE_VIEW_DESC1& game_desc);
const D3D11_RENDER_TARGET_VIEW_DESC1* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_RENDER_TARGET_VIEW_DESC1* desc, ID3D11RenderTargetView* view, D3D11_RENDER_TARGET_VIEW_DESC1& game_desc);
const D3D11_UNORDERED_ACCESS_VIEW_DESC1* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ID3D11UnorderedAccessView* view, D3D11_UNORDERED_ACCESS_VIEW_DESC1& game_desc);
const D3D11_DEPTH_STENCIL_VIEW_DESC* UpgradeView(ID3D11Device* device, ID3D11Resource* resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView* view, D3D11_DEPTH_STENCIL_VIEW_DESC& game_desc);
// Binds, while swapping: each view of a mirrored texture in the detour's copy of the array replaced by its mirror's
void SwapViews(ID3D11DeviceContext* context, ShaderStage stage, UINT start, ID3D11ShaderResourceView** views, UINT count);
// Scaled targets are bound without the depth stencil: it's never scaled
void SwapTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView*& depth_stencil);
void SwapViews(ID3D11DeviceContext* context, ShaderStage stage, UINT start, ID3D11UnorderedAccessView** views, UINT count);
ID3D11View* FindMirrorView(ID3D11View* view);
ID3D11ShaderResourceView* FindMirrorView(ID3D11ShaderResourceView* view);
ID3D11RenderTargetView* FindMirrorView(ID3D11RenderTargetView* view);
ID3D11UnorderedAccessView* FindMirrorView(ID3D11UnorderedAccessView* view);
ID3D11DepthStencilView* FindMirrorView(ID3D11DepthStencilView* view);
ID3D11View* FindOriginalView(ID3D11View* mirror_view);

template <typename View>
View* FindOriginalView(View* mirror_view)
{
   return static_cast<View*>(FindOriginalView(static_cast<ID3D11View*>(mirror_view)));
}

template <typename View>
View* GetEffectiveView(View* view)
{
   if (!view || !IsSwapping())
      return view;
   if (View* mirror = FindMirrorView(view))
      return mirror;
   return view;
}

void TrackView(ID3D11Resource* resource, ID3D11View* view);
ID3D11Resource* GetViewResource(ID3D11View* view);
std::vector<ID3D11View*> GetResourceViews(ID3D11Resource* resource);

// Propagates direct chains when swapping and resolves copy/resolve targets to their effective resources
void PrepareCopyTargets(ID3D11DeviceContext* context, ID3D11Resource*& destination, ID3D11Resource*& source);
// True: Luma issued the call, the game's doesn't run.
bool RedirectCopy(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source);
bool RedirectCopyRegion(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, UINT x, UINT y, UINT z, ID3D11Resource* source,
   UINT source_subresource, const D3D11_BOX* box, UINT copy_flags);
bool RedirectResolve(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, ID3D11Resource* source, UINT source_subresource,
   DXGI_FORMAT format);
bool RedirectClear(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const FLOAT color[4]);
bool RedirectClear(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil);
bool RedirectClear(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* view, const UINT values[4]);
bool RedirectClear(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* view, const FLOAT values[4]);
bool RedirectClearView(ID3D11DeviceContext* context, ID3D11View* view, const FLOAT color[4], const D3D11_RECT* rects, UINT rect_count);
// UpdateSubresource: into a texture upgraded in place the data is converted and written by Luma (true: the game's call doesn't run);
// into a mirrored one it's converted into its mirror as well
bool WriteSubresource(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box, const void* data, UINT row_pitch, UINT depth_pitch);
// Map/Unmap of a mirrored texture: asserts on CPU reads and converts CPU writes into the mirror at Unmap
void TrackMappedMirror(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& mapped);
void CommitMappedMirror(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource);
void DiscardMappedMirror(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource);
// Resolves between a mirror and a texture of another family, which run on the game's textures
uint32_t GetUnhandledResolves();

void ForgetContextState(ID3D11DeviceContext* context);
std::optional<ContextScalingSnapshot> GetContextScalingSnapshot(ID3D11DeviceContext* context);
// The game's pixels per bound viewport pixel, 1 when the viewports aren't scaled
Math::float2 GetPositionScale(ID3D11DeviceContext* context);
} // namespace D3D11
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
