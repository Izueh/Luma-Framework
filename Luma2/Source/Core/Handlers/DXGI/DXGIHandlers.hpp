#pragma once

#include <optional>

#include <d3d12.h>
#include <dxgi1_6.h>

#include "Common/Api.hpp"
#include "Hooks/DXGI/DXGISwapchainProxy.hpp"

namespace Luma {
namespace Handlers {

// ---- Swapchain creation and destruction ----

// creator is the real D3D11 device or a D3D12 command queue.
HRESULT FinishCreation(IDXGISwapChain* swapchain, HRESULT result);
void RetirePhysicalSwapchain(IDXGISwapChain* swapchain);
bool IsTrackedGamePresenter(IUnknown* creator);
void PreCreateSwapChain(IUnknown* creator, DXGI_SWAP_CHAIN_DESC& desc, std::optional<Api> known_api = std::nullopt);
void PreCreateSwapChainForHwnd(IUnknown* creator, DXGI_SWAP_CHAIN_DESC1& desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen_desc, HWND& hwnd);
// Reporting a swapchain twice is harmless
void PostCreateSwapChain(IDXGISwapChain* swapchain, IUnknown* creator);
// Null for a swapchain presenting through another API.
ID3D12CommandQueue* FindSwapchainQueue(IDXGISwapChain* swapchain);
// A D3D12 game's swapchain created by Luma's frame generation instead of DXGI. False: DXGI creates it.
bool CreateSwapChainFrameGen(IDXGIFactory* factory, IUnknown* creator, const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out_swapchain);
bool CreateSwapChainForHwndFrameGen(IDXGIFactory2* factory, IUnknown* creator, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, IDXGISwapChain1** out_swapchain);
// Flags the FG session for cleanup outside the swapchain's release; the SDK may still hold the swapchain.
void NotifyFrameGenerationSwapchainReleased(IDXGISwapChain* swapchain);
// Before a resize or fullscreen change: the backend stops generating until the next present
bool SuspendFrameGeneration(IDXGISwapChain* swapchain);

// Borrowed output, valid until ReleaseRealSwapchain. Null when the real chain still presents.
IDXGISwapChain* OnSwapchainProxyCreated(IDXGISwapChain* real, bool above_reshade);
// Just before the proxy releases its real swapchain: what Luma attached to it goes first (a D3D11 swapchain's D3D12 presenter).
void ReleaseRealSwapchain(IDXGISwapChain* real, bool frame_generation);
void OnSwapChainDestroyed(IDXGISwapChain* swapchain);
// The game released this device: its swapchains are no longer reported to the game, even while they're alive
void ForgetSwapchains(const void* device);

// ---- Proxy and overlay routing ----

// After PostCreateSwapChain: the game gets a proxy of it (Hooks::SwapchainProxy)
bool ShouldWrapSwapChain(IDXGISwapChain* swapchain);
// What ReShade's calls on the game's proxy of it get (Display::Swapchain::DXGI)
Hooks::SwapchainProxy::ReShadeSwapchainView GetReShadeSwapchainView(IDXGISwapChain* swapchain);
// An overlay asked the game's proxy for a buffer or the index: it gets the real ones, composed first on the presenting thread
void OnOverlayBufferRequest(IDXGISwapChain* swapchain);
bool HasPendingOutput(IDXGISwapChain* swapchain);
void CommitOutput(IDXGISwapChain* swapchain);
void PublishOverlayColorSpace(IDXGISwapChain* swapchain);
void OnPresentHookChanged(IDXGISwapChain* swapchain);

// ---- Resize and fullscreen ----

// `node_masks` and `present_queues` are only set by ResizeBuffers1
HRESULT PreResizeBuffers(IDXGISwapChain* swapchain, UINT& count, UINT& width, UINT& height, DXGI_FORMAT& format, UINT& flags, const UINT* node_masks,
   IUnknown* const* present_queues);
// Also after a resize that failed
HRESULT PostResizeBuffers(IDXGISwapChain* swapchain, HRESULT result);
// True skips the call
bool PreSetFullscreenState(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* output);
std::optional<BOOL> GetFullscreenState(IDXGISwapChain* swapchain);

// Buffer and index queries (empty lets the call through; `third_party`: caller is an overlay's code)
std::optional<HRESULT> GetBuffer(IDXGISwapChain* swapchain, UINT index, REFIID riid, void** buffer, bool third_party);
std::optional<UINT> GetCurrentBackBufferIndex(IDXGISwapChain* swapchain, bool third_party);

// ---- Color space, HDR and display spoofing ----

bool PreSetColorSpace(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE color_space);
// A color space was set on the real swapchain (by the game, or by Luma where it owns it)
void PostSetColorSpace(IDXGISwapChain3* swapchain, DXGI_COLOR_SPACE_TYPE color_space);
bool PreSetHdrMetadata(IDXGISwapChain* swapchain, DXGI_HDR_METADATA_TYPE type, UINT size, const void* metadata);
// What the game is told about the display (Display::Spoofing)
void PostCheckColorSpaceSupport(IDXGISwapChain* swapchain, DXGI_COLOR_SPACE_TYPE color_space, UINT& support);
void PostGetOutputDesc1(IDXGIOutput6* output, DXGI_OUTPUT_DESC1& desc);

// ---- Present ----

// Luma's present work, up to and including the display composition: at ReShade's present event, before its effects, when its bridge is
// on, otherwise in PrePresent
void PrePresentWork(IDXGISwapChain* swapchain);
bool IsGameSwapchain(IDXGISwapChain* swapchain);
std::optional<HRESULT> TestVisiblePresent(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags);
HRESULT StageInteropPresent(IDXGISwapChain* swapchain);
HRESULT PresentStaged(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags, bool submitted);
// Inside the proxy's Present, after composition: a frame generation swapchain's backend tags the frame
void BeginFrameGenerationPresent(IDXGISwapChain* swapchain);
// Not for DXGI_PRESENT_TEST. `flags` can gain tearing. `present_work_done`: ReShade's present event ran PrePresentWork for this present;
// Luma's overlay is drawn here either way, after ReShade's effects and overlay.
void PrePresent(IDXGISwapChain* swapchain, UINT sync_interval, UINT& flags, bool present_work_done);
// Composition wrote the whole buffer: Present1's dirty rects and scroll don't apply
bool ComposesWholeBuffer(IDXGISwapChain* swapchain);
// After a present that succeeded
HRESULT PostPresent(IDXGISwapChain* swapchain, HRESULT result);
// A game present failed: when the device was lost, what the GPU was running (DRED)
void PresentFailed(IDXGISwapChain* swapchain, HRESULT result);
} // namespace Handlers
} // namespace Luma
