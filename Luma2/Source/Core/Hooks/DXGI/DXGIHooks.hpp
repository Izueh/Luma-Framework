#pragma once

#include <optional>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Hooks/DXGI/DXGISwapchainProxy.hpp"

namespace Luma {
namespace Hooks {
namespace DXGI {
// A live replacement of the real swapchain (Handlers::ReplaceSwapchain): its last Present finished and its present work isn't running here
bool IsPresentIdle(IDXGISwapChain* swapchain);
// The flags the game asked for
std::optional<UINT> GetGameFlags(IDXGISwapChain* swapchain);
// What the game was told of the swapchain, to move onto its replacement
Microsoft::WRL::ComPtr<IUnknown> RetainGameView(IDXGISwapChain* swapchain);
// A replacement becomes the game's: its view, its release tracked, and DXGI's methods taken from it when it's native
bool AdoptReplacement(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue, IUnknown* game_view, bool frame_generation);

// The proxy of a frame generation swapchain: the game's calls handled as the hooks of a native one would
void NotifyFrameGenerationSwapchainReleased(IDXGISwapChain* swapchain);
void SuspendFrameGeneration(IDXGISwapChain* swapchain);
std::optional<HRESULT> GetGameBuffer(IDXGISwapChain* swapchain, UINT index, REFIID riid, void** buffer, const void* caller);
std::optional<UINT> GetGameBufferIndex(IDXGISwapChain* swapchain, const void* caller);
void ApplyGameDesc(IDXGISwapChain* swapchain, DXGI_SWAP_CHAIN_DESC& desc);
void ApplyGameDesc(IDXGISwapChain* swapchain, DXGI_SWAP_CHAIN_DESC1& desc);
HRESULT ResizeFrameGenerationSwapchain(IDXGISwapChain* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags);
HRESULT ResizeFrameGenerationSwapchain(IDXGISwapChain3* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
   const UINT* node_masks, IUnknown* const* present_queues);
HRESULT SetFrameGenerationFullscreen(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* output);
std::optional<BOOL> GetGameFullscreen(IDXGISwapChain* swapchain);
HRESULT SetFrameGenerationColorSpace(IDXGISwapChain3* swapchain, DXGI_COLOR_SPACE_TYPE color_space);
HRESULT SetFrameGenerationHdrMetadata(IDXGISwapChain4* swapchain, DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata);
// Luma's handling of the game's present (composition, the overlay): false when it isn't the game's (a test). `flags` can gain tearing.
// The present work (up to the composition) is skipped when ReShade's present event ran it for this swapchain.
bool PresentPrologue(IDXGISwapChain* swapchain, UINT sync_interval, UINT& flags);
// At ReShade's present event, before its effects: Luma's present work for the Present that follows on this thread, then the window for
// ReShade's work opens. False when it didn't run: inside Luma's scope, or a swapchain whose Present Luma doesn't see.
bool RunPresentWorkAtEvent(IDXGISwapChain* swapchain);
// First in every Luma Present: closes that window, so the prologue that follows skips the present work the event ran
void CloseThirdPartyWorkWindowAtPresent();
// At ReShade's finish_present event: true when no Luma Present came to close the window, which is closed here
bool CloseThirdPartyWorkWindowAtFinishPresent();
// The proxy's Present: the prologue unless `prologue` says it ran (and whether it was the game's), then the real one through its vtable
// (every tool's hook) inside Luma's scope
HRESULT PresentForGame(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters, bool present1,
   std::optional<bool> prologue = std::nullopt);
// An overlay asked the proxy for a buffer or the index (Display::Swapchain::DXGI::ComposeForOverlay)
void OnOverlayBufferRequest(IDXGISwapChain* swapchain);
// What ReShade's calls on this swapchain get (Display::Swapchain::DXGI)
SwapchainProxy::ReShadeSwapchainView GetReShadeSwapchainView(IDXGISwapChain* swapchain);
// ReShade's present event ran the present work of this swapchain on this thread, and Luma's Present hasn't come yet
bool IsThirdPartyWorkWindowOpenFor(IDXGISwapChain* swapchain);

// Direct calls into System32 dxgi.dll (below Luma and third-party overlay hooks) for Luma's own detached UI swapchains
HRESULT CreateFactory1Direct(REFIID riid, void** factory);
HRESULT CreateSwapChainDirect(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapchain);
HRESULT CreateSwapChainForHwndDirect(IDXGIFactory2* factory, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, IDXGISwapChain1** swapchain);
HRESULT PresentDirect(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags);
} // namespace DXGI
} // namespace Hooks
} // namespace Luma
