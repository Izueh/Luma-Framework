#pragma once

#include <optional>

#include <dxgi1_6.h>

#include "Hooks/DXGI/DXGISwapchainProxy.hpp"

namespace Luma {
namespace Hooks {
namespace DXGI {

struct PresentFrame
{
   IDXGISwapChain* swapchain;
   bool is_game;
   bool visible_only = false;
   bool staged = false;
   bool visible_retry = false;
   UINT sync_interval = 0;
   UINT flags = 0;

   // Only a successful interop stage can replace the native call. TEST and nested presents pass through.
   constexpr bool NeedsNativePresent() const { return !staged || (!visible_only && !visible_retry); }
};

bool UsesRealBuffers(const void* caller);

// Its last Present finished and its present work isn't running here
bool IsPresentIdle(IDXGISwapChain* swapchain);

// The proxy of a frame generation swapchain: the game's calls handled as the hooks of a native one would
bool SuspendFrameGeneration(IDXGISwapChain* swapchain);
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
// At ReShade's present event, before its effects: Luma's present work for the Present that follows on this thread, then the window for
// ReShade's work opens. False when it didn't run: inside Luma's scope, or a swapchain whose Present Luma doesn't see.
bool RunPresentWorkAtEvent(IDXGISwapChain* swapchain);
// First in every Luma Present: closes that window, so the prologue that follows skips the present work the event ran. Returns the matching chain.
IDXGISwapChain* CloseThirdPartyWorkWindowAtPresent();
// At ReShade's finish_present event: true when no Luma Present came to close the window, which is closed here
bool CloseThirdPartyWorkWindowAtFinishPresent();

bool PresentPrologue(IDXGISwapChain* swapchain, UINT sync_interval, UINT& flags);
HRESULT FinishStagedPresent(const PresentFrame& frame, HRESULT result);
HRESULT PresentForGame(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters, bool present1,
   PresentFrame* outer);
// An overlay asked the proxy for a buffer or the index (Display::Swapchain::DXGI::ComposeForOverlay)
void OnOverlayBufferRequest(IDXGISwapChain* swapchain);
SwapchainProxy::ReShadeSwapchainView GetReShadeSwapchainView(IDXGISwapChain* swapchain);
// ReShade's present event ran the present work of this swapchain on this thread, and Luma's Present hasn't come yet
bool IsThirdPartyWorkWindowOpenFor(IDXGISwapChain* swapchain);

// Recover a factory created before the DXGI export hooks were installed.
void ObserveDevice(IUnknown* device);
void InitializeD3D11OverlayFactory();

void ObserveGameFactory(HRESULT result, void** factory);

// Bypass Luma's own hook via its saved target. Earlier hooks can still be in the chain.
// Use direct swapchain creation and presentation for the detached UI only.
HRESULT CreateFactory1Direct(REFIID riid, void** factory);
HRESULT CreateSwapChainDirect(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapchain);
HRESULT CreateSwapChainForHwndDirect(IDXGIFactory2* factory, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, IDXGISwapChain1** swapchain);
HRESULT PresentDirect(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags);
} // namespace DXGI
} // namespace Hooks
} // namespace Luma
