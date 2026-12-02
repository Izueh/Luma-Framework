#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include "Display/DisplayComposition.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"

// The swapchain's D3D11 part: the game's back buffer, and composition on the immediate context. Inside Luma's scope.
namespace Luma {
namespace Display {
namespace Swapchain {
namespace D3D11 {
// What composition keeps between presents: the view it reads, and the texture it reads through when the source can't be read
// directly (in place, or a multisampled buffer)
struct Composition
{
   Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
   Microsoft::WRL::ComPtr<ID3D11Resource> viewed;
   // Frame generation's hudless image composed (ComposeHudless), and the view of the "fg_hudless" it's composed from
   Microsoft::WRL::ComPtr<ID3D11Texture2D> hudless;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hudless_view;
   Microsoft::WRL::ComPtr<ID3D11Resource> hudless_viewed;
};

// The game's back buffer (D3D11 swapchains have one the game writes, whatever their count), with a mirror when the upgrade rules match it
Microsoft::WRL::ComPtr<ID3D11Texture2D> CreateBuffer(ID3D11Device* device, const DXGI::BufferDesc& desc);
// `game_buffer` (Mirror) into the real buffer, or the real buffer into itself (in place: null). False when Luma's shaders weren't ready:
// a Mirror buffer then gets the game's image copied, or black.
bool Compose(IDXGISwapChain* swapchain, ID3D11Device* device, ID3D11Texture2D* game_buffer, Composition& composition, const Display::Composition::Pass& pass);
// Frame generation's hudless image: Resources::Database's "fg_hudless" (drawn by the game mod like the game's image, without its UI, in
// its encoding and size) composed like it with `pass` (MakeHudlessPass) into a texture of the real buffer's format and size, which FG
// interpolates. Null when there's none this frame, it isn't the game's image's size, or composition's shaders aren't ready.
ID3D11Texture2D* ComposeHudless(IDXGISwapChain* swapchain, ID3D11Device* device, UINT game_width, UINT game_height, Composition& composition,
   const Display::Composition::Pass& pass);
// Before Luma resizes the real buffers: nothing of Luma's refers to them
void PrepareResize(ID3D11Device* device, Composition& composition);
} // namespace D3D11
} // namespace Swapchain
} // namespace Display
} // namespace Luma
