#pragma once

#include <expected>
#include <optional>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Common/Api.hpp"
#include "Display/DXGI/DXGIPresenter.hpp"
#include "Hooks/DXGI/DXGISwapchainProxy.hpp"

namespace Luma {
namespace Handlers {

// ---- Swapchain creation and destruction ----

// creator is the real D3D11 device or a D3D12 command queue.
void PreCreateSwapChain(IUnknown* creator, DXGI_SWAP_CHAIN_DESC& desc, std::optional<Api> known_api = std::nullopt);
void PreCreateSwapChainForHwnd(IUnknown* creator, DXGI_SWAP_CHAIN_DESC1& desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC& fullscreen_desc, HWND& hwnd);
// Reporting a swapchain twice is harmless
void PostCreateSwapChain(IDXGISwapChain* swapchain, IUnknown* creator);
// Null for a swapchain presenting through another API.
ID3D12CommandQueue* FindSwapchainQueue(IDXGISwapChain* swapchain);
// A real swapchain Luma created in place of another (a live provider switch), reported like the game's
void TrackReplacementSwapChain(IDXGISwapChain* swapchain, const Display::Swapchain::DXGI::Presenter& presenter);
// A D3D12 game's swapchain created by Luma's frame generation instead of DXGI. False: DXGI creates it.
bool CreateSwapChainFrameGen(IDXGIFactory* factory, IUnknown* creator, const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out_swapchain);
bool CreateSwapChainForHwndFrameGen(IDXGIFactory2* factory, IUnknown* creator, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, IDXGISwapChain1** out_swapchain);
// Flags the FG session for cleanup outside the swapchain's release; the SDK may still hold the swapchain.
void NotifyFrameGenerationSwapchainReleased(IDXGISwapChain* swapchain);
// Before a resize, a fullscreen change or a replacement: the backend stops generating until the next present
void SuspendFrameGeneration(IDXGISwapChain* swapchain);

// Live frame generation provider switch. A Mirror swapchain's game-facing proxy (Hooks::SwapchainProxy; `proxy` is the same object across replacements) asks at a normal Present, holding its binding alone: prepare, release its real swapchain, replace, then finish.
// D3D12 replaces it with the provider's. D3D11 moves it between the game's window (frame generation off) and a hidden one, with Luma's D3D12 swapchain on the game's for frame generation: a D3D11 game pays for that copy only while frame generation is selected.
struct SwapchainBinding
{
   IDXGISwapChain* real = nullptr;
   bool frame_generation = false;
   // An overlay holds the real buffers: they're released through a resize first
   bool overlay_has_real_buffers = false;
   // The switch runs inside ReShade's ResizeBuffers, from the proxy's Present: this frame's present work, done at ReShade's present event
   // on the old buffers, is done again on the new ones by the prologue
   bool through_reshade = false;
   // The highest IDXGISwapChain version the game was given: the replacement must have it
   uint32_t interface_version = 0;
};

// What the replacement keeps of the swapchain it replaces
struct SwapchainReplacement
{
   Microsoft::WRL::ComPtr<IUnknown> display_state;
   Microsoft::WRL::ComPtr<IUnknown> game_view;
   Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
   // The presenter: a D3D12 queue and its device, or a D3D11 device
   Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   Microsoft::WRL::ComPtr<ID3D11Device> device_11;
   Microsoft::WRL::ComPtr<IDXGIOutput> output;
   // The game's window. A D3D11 swapchain moves to a hidden one while frame generation presents on it through Luma's D3D12 swapchain.
   HWND window = nullptr;
   DXGI_SWAP_CHAIN_DESC1 desc = {};
   std::optional<UINT> frame_latency;
   uint32_t interface_version = 0; // SwapchainBinding::interface_version
};

struct ReplacedSwapchain
{
   Microsoft::WRL::ComPtr<IDXGISwapChain> swapchain;
   bool frame_generation = false;
};

void OnSwapchainProxyCreated(const void* proxy, IDXGISwapChain* real, bool frame_generation);
void OnSwapchainProxyReleased(const void* proxy);
// A tool got the real swapchain (an interface of it, its waitable object): it can't be replaced any more. True when that ended switching.
bool OnRealSwapchainExposed(const void* proxy);
// The selected provider isn't the one the proxy's swapchain was last made for. Every Present: cheap.
bool WantsSwapchainReplacement(const void* proxy);
// Empty: the swapchain stays (the selection is handled, or the present isn't idle yet and it's asked again at the next one)
std::optional<SwapchainReplacement> PrepareSwapchainReplacement(const void* proxy, const SwapchainBinding& binding);
// A provider change that leaves the game's swapchain: a D3D11 game's frame generation presents through Luma's own D3D12 swapchain, which
// is created again. False when the switch replaces the game's swapchain instead (PrepareSwapchainReplacement).
bool SwitchProviderInPlace(const void* proxy, IDXGISwapChain* real);
// Just before the proxy releases its real swapchain for the replacement: what Luma attached to it goes first (a D3D11 swapchain's D3D12
// one, which holds the game's window)
void ReleasingRealSwapchain(IDXGISwapChain* real);
// Once the proxy released its real swapchain: the selected provider's, else a plain one, else the error (the proxy has none)
std::expected<ReplacedSwapchain, HRESULT> ReplaceSwapchain(const void* proxy, const SwapchainReplacement& replacement);
// Once the proxy holds the replacement: the game's frame latency, Mirror's output and the swapchain's report
void FinishSwapchainReplacement(IDXGISwapChain* swapchain, const SwapchainReplacement& replacement);
// The frame's composition again, into a replacement made after the present work ran (Hooks::DXGI::ComposeReplacement)
void ComposeReplacement(IDXGISwapChain* replacement);
// A prepared replacement that couldn't run (ReShade's wrapper didn't reach the proxy): this swapchain stops switching live
void AbandonSwapchainReplacement(const void* proxy, HRESULT error);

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

// ---- Resize and fullscreen ----

// `node_masks` and `present_queues` are only set by ResizeBuffers1
void PreResizeBuffers(IDXGISwapChain* swapchain, UINT& count, UINT& width, UINT& height, DXGI_FORMAT& format, UINT& flags, const UINT* node_masks,
   IUnknown* const* present_queues);
// Also after a resize that failed
void PostResizeBuffers(IDXGISwapChain* swapchain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, bool succeeded);
// True skips the call
bool PreSetFullscreenState(IDXGISwapChain* swapchain, BOOL fullscreen, IDXGIOutput* output);
std::optional<BOOL> GetFullscreenState(IDXGISwapChain* swapchain);
// True: the game gets Luma's semaphore, relayed from the real swapchain's (Mirror, whose real swapchain a live FG switch replaces)
bool PreGetFrameLatencyWaitableObject(IDXGISwapChain* swapchain);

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
// Inside the proxy's Present, after composition: a frame generation swapchain's backend tags the frame
void BeginFrameGenerationPresent(IDXGISwapChain* swapchain);
// Not for DXGI_PRESENT_TEST. `flags` can gain tearing. `present_work_done`: ReShade's present event ran PrePresentWork for this present;
// Luma's overlay is drawn here either way, after ReShade's effects and overlay.
void PrePresent(IDXGISwapChain* swapchain, UINT sync_interval, UINT& flags, bool present_work_done);
// Composition wrote the whole buffer: Present1's dirty rects and scroll don't apply
bool ComposesWholeBuffer(IDXGISwapChain* swapchain);
// After a present that succeeded
void PostPresent(IDXGISwapChain* swapchain);
// A game present failed: when the device was lost, what the GPU was running (DRED)
void PresentFailed(IDXGISwapChain* swapchain, HRESULT result);
} // namespace Handlers
} // namespace Luma
