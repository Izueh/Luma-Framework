#pragma once

#include <expected>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Effects/FrameGeneration/FrameGeneration.hpp"

namespace Luma {
namespace Effects {
namespace FG {
// Device lifecycle
void CreateDeviceObjects(ID3D12Device* device);
void ReleaseDeviceObjects(ID3D12Device* device);

// Inputs
// At the game's TAA draw, on its command list: copies the tagged Scene::DEPTH and Scene::MOTION_VECTORS (in PIXEL_SHADER_RESOURCE there,
// restored after the copy). FG reads them at the present, when the game may already have reused the originals, and in a known state.
void CaptureInputs(ID3D12GraphicsCommandList* command_list, bool dynamic_resolution);
// Snapshots of a D3D12 game, taken on its command list. `*_state` is each resource's state there, restored after the copy.
void CaptureHudless(ID3D12GraphicsCommandList* command_list, ID3D12Resource* hudless, D3D12_RESOURCE_STATES hudless_state, ID3D12Resource* ui = nullptr,
   D3D12_RESOURCE_STATES ui_state = D3D12_RESOURCE_STATE_COMMON);
// A D3D12 game's present work: its snapshots for BeginPresent
void UpdateAtPresent(ID3D12Device* device, IDXGISwapChain* swapchain);
// Display composition's hudless image for this present (Display::Swapchain::D3D12::ComposeHudless), in the common state on the presenting
// queue. A hudless snapshot (CaptureHudless) wins over it.
void SetComposedHudless(ID3D12Device* device, ID3D12Resource* hudless);

namespace D3D12 {
// The real swapchain an FG backend creates in place of DXGI, for the game's D3D12 queue or the D3D11 proxy's
struct SwapchainRequest
{
   IDXGIFactory2* factory = nullptr;
   ID3D12CommandQueue* queue = nullptr;
   HWND window = nullptr;
   const DXGI_SWAP_CHAIN_DESC1* desc = nullptr;
   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc = nullptr;
   IDXGIOutput* output = nullptr;
};

// What the frame being presented gives FG. A null resource wasn't captured this frame.
struct FrameInputs
{
   // Where the resources are in their current state; null: they stay valid until the next present
   ID3D12GraphicsCommandList* command_list = nullptr;
   FrameConstants constants;
   ID3D12Resource* depth = nullptr;
   ID3D12Resource* motion_vectors = nullptr;
   ID3D12Resource* hudless = nullptr;
   ID3D12Resource* ui = nullptr;
   bool hdr = false;
};

// Swapchain
// The swapchain from the first backend of the user's choice that loads, or an error (S_FALSE when FG isn't selected): DXGI creates it
// then. The backend is released once the game has released the swapchain, at the next creation or with the device.
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(const SwapchainRequest& request);

// Present
// Around the real Present of a queue with a session: inputs and latency markers before, the backend's status and the latency sleep after
void BeginPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, const FrameInputs& inputs);
void BeginPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, bool hdr);
void EndPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
void SuspendSwapchain(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
bool OwnsSwapchain(IDXGISwapChain* swapchain);
std::optional<Type> GetSwapchainType(IDXGISwapChain* swapchain);
void NotifyGameSwapchainReleased(IDXGISwapChain* swapchain);
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
