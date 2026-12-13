#pragma once

#include <expected>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

namespace Luma {
namespace Display {
namespace D3D11 {
namespace D3D12SwapchainProxy {
// Frame generation's part (Effects stays above Display): creating the D3D12 swapchain in place of DXGI, and the work around its Present
// An error (S_FALSE when FG isn't selected) lets DXGI create the swapchain.
using SwapchainCreateHook = std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> (*)(ID3D11Device* device_11, IDXGIFactory4* factory,
   ID3D12CommandQueue* queue, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc);
// `list` is the proxy's, recorded before its Present: where the D3D11 inputs it shares are in the common state
using PrePresentHook = void (*)(ID3D11Device* device_11, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, ID3D12GraphicsCommandList* command_list, bool hdr);
using PostPresentHook = HRESULT (*)(ID3D11Device* device_11, ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
using SuspendHook = bool (*)(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
using ReleaseHook = void (*)(IDXGISwapChain* swapchain);

void SetSwapchainCreateHook(SwapchainCreateHook hook);
void SetPresentHooks(PrePresentHook pre_hook, PostPresentHook post_hook);
void SetLifetimeHooks(SuspendHook suspend, ReleaseHook release);

// Resolves a hidden proxy window to its game window; otherwise returns window unchanged.
HWND GetGameWindow(HWND window);

HWND CreateHiddenWindow(HWND game_window);
// One Attach didn't take: the attached swapchain's goes with its state
void DestroyHiddenWindow(HWND hidden_window);

bool Attach(IDXGISwapChain* game_swapchain, ID3D11Device* device, HWND game_window, HWND hidden_window, UINT width, UINT height, UINT buffer_count,
   DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space, bool tearing);

// The D3D12 swapchain goes (the provider stopped first): the game's window is free for another. The hidden one stays with the D3D11 swapchain.
void Detach(IDXGISwapChain* game_swapchain);
ID3D12CommandQueue* GetQueue(IDXGISwapChain* game_swapchain);
IDXGISwapChain* GetFrameGenerationSwapchain(IDXGISwapChain* game_swapchain);
bool IsProxied(IDXGISwapChain* game_swapchain);
IDXGISwapChain3* GetD3D12Swapchain(IDXGISwapChain* game_swapchain);

HRESULT Resize(IDXGISwapChain* game_swapchain, UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, DXGI_COLOR_SPACE_TYPE color_space,
   bool mirror);
bool SetColorSpace(IDXGISwapChain* game_swapchain, DXGI_COLOR_SPACE_TYPE color_space);
bool SetHdrMetadata(IDXGISwapChain* game_swapchain, DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata);

// S_FALSE for an ordinary swapchain. Copy before the hidden D3D11 flip, submit after overlay hooks unwind.
HRESULT StagePresent(IDXGISwapChain* game_swapchain);
HRESULT PresentStaged(IDXGISwapChain* game_swapchain, UINT sync_interval, UINT flags, bool submitted);
} // namespace D3D12SwapchainProxy
} // namespace D3D11
} // namespace Display
} // namespace Luma
