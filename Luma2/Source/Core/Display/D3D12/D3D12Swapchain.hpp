#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "Display/D3D12/D3D12Composition.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {
namespace D3D12 {

// One of the game's back buffers, in the common state (a back buffer's at creation), with a mirror when the upgrade rules match it
Microsoft::WRL::ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, const DXGI::BufferDesc& desc, UINT index);
// Null game_buffer composes the real buffer in place; otherwise composes the game's mirror buffer.
bool Compose(IDXGISwapChain* swapchain, Display::Composition::D3D12::Renderer& renderer, ID3D12Resource* game_buffer, const Display::Composition::Pass& pass);
// Composes this frame's fg_hudless into renderer-owned output format/size, without UI/development views; leaves COMMON.
// Null if missing, wrong game-image size, or shaders are not ready.
ID3D12Resource* ComposeHudless(IDXGISwapChain* swapchain, Display::Composition::D3D12::Renderer& renderer, UINT game_width, UINT game_height,
   const Display::Composition::Pass& pass);
} // namespace D3D12
} // namespace Swapchain
} // namespace Display
} // namespace Luma
