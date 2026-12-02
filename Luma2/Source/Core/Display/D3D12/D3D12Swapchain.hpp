#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "Display/D3D12/D3D12Composition.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"

// The swapchain's D3D12 part: the game's back buffers, and composition on the presenting queue. Inside Luma's scope.
namespace Luma {
namespace Display {
namespace Swapchain {
namespace D3D12 {
// One of the game's back buffers, in the common state (a back buffer's at creation), with a mirror when the upgrade rules match it
Microsoft::WRL::ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, const DXGI::BufferDesc& desc, UINT index);
// `game_buffer` (Mirror) into the real buffer presented next, or that buffer into itself (in place: null)
bool Compose(IDXGISwapChain* swapchain, Display::Composition::D3D12::Renderer& renderer, ID3D12Resource* game_buffer, const Display::Composition::Pass& pass);
// Frame generation's hudless image: Resources::Database's "fg_hudless" (drawn by the game mod like the game's image, without its UI, in
// its encoding and size) composed like it with `pass` (MakeHudlessPass) into `target`, a texture of the real buffer's format and size left
// in the common state, which FG interpolates. Null when there's none this frame, it isn't the game's image's size, or composition's
// shaders aren't ready.
ID3D12Resource* ComposeHudless(IDXGISwapChain* swapchain, Display::Composition::D3D12::Renderer& renderer, UINT game_width, UINT game_height,
   Microsoft::WRL::ComPtr<ID3D12Resource>& target, const Display::Composition::Pass& pass);
} // namespace D3D12
} // namespace Swapchain
} // namespace Display
} // namespace Luma
