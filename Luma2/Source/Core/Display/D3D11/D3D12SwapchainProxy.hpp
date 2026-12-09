#pragma once

#include <expected>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

namespace Luma {
namespace Display {
namespace D3D11 {
// Presents a D3D11 game's composed back buffer through a real OS-visible D3D12 flip-model swapchain
// backed by the shared D3D12Interop device/queue, enabling DX12-only Frame Generation (XeSS-FG, DLSS-G, FSR FG) on D3D11 games.
namespace D3D12SwapchainProxy {
// Frame generation's part (Effects stays above Display): creating the D3D12 swapchain in place of DXGI, and the work around its Present
// An error (S_FALSE when FG isn't selected) lets DXGI create the swapchain.
using SwapchainCreateHook = std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> (*)(ID3D11Device* device_11, IDXGIFactory4* factory,
   ID3D12CommandQueue* queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc);
// `list` is the proxy's, recorded before its Present: where the D3D11 inputs it shares are in the common state
using PrePresentHook = void (*)(ID3D11Device* device_11, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, ID3D12GraphicsCommandList* command_list, bool hdr);
using PostPresentHook = void (*)(ID3D11Device* device_11, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
using SuspendHook = void (*)(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
using ReleaseHook = void (*)(IDXGISwapChain* swapchain);

void SetSwapchainCreateHook(SwapchainCreateHook hook);
void SetPresentHooks(PrePresentHook pre_hook, PostPresentHook post_hook);
void SetLifetimeHooks(SuspendHook suspend, ReleaseHook release);

// If `window` is a hidden proxy window created by Luma, returns the real game HWND; otherwise returns `window`.
HWND GetGameWindow(HWND window);

// Creates a hidden offscreen window for the game's D3D11 swapchain when D3D12 proxying is requested; returns nullptr on failure.
HWND CreateHiddenWindow(HWND game_window);

// Attaches a real OS-visible D3D12 swapchain on `game_window` to `game_swapchain`.
bool Attach(IDXGISwapChain* game_swapchain, ID3D11Device* device, HWND game_window, HWND hidden_window, UINT width, UINT height, UINT buffer_count,
   DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space, bool tearing);

void Detach(IDXGISwapChain* game_swapchain);
bool IsProxied(IDXGISwapChain* game_swapchain);
IDXGISwapChain3* GetD3D12Swapchain(IDXGISwapChain* game_swapchain);

bool Resize(IDXGISwapChain* game_swapchain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space);
bool SetColorSpace(IDXGISwapChain* game_swapchain, DXGI_COLOR_SPACE_TYPE color_space);
bool SetHdrMetadata(IDXGISwapChain* game_swapchain, DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata);

// Copies `composed_back_buffer` to the shared D3D11<->D3D12 texture, blits to the D3D12 swapchain back buffer, and presents it.
bool Present(IDXGISwapChain* game_swapchain, ID3D11DeviceContext* context, ID3D11Resource* composed_back_buffer, UINT sync_interval, UINT flags);
} // namespace D3D12SwapchainProxy
} // namespace D3D11
} // namespace Display
} // namespace Luma
