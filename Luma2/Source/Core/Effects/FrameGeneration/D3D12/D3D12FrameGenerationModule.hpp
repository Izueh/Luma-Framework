#pragma once

#include <expected>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGeneration.hpp"

namespace Luma {
namespace Effects {
namespace FG {

// Core's present and display composition integration. Games supply database tags.
void UpdateAtPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
// Null suppresses the raw HUD-less tag when required display composition failed.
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

// What the frame being presented gives FG. Null means no current-frame tag.
struct FrameInputs
{
   // Where the resources are in their current state; null: they stay valid until the next present
   ID3D12GraphicsCommandList* command_list = nullptr;
   FrameConstants constants;
   ID3D12Resource* depth = nullptr;
   ID3D12Resource* motion_vectors = nullptr;
   ID3D12Resource* hudless = nullptr;
   ID3D12Resource* ui = nullptr;
   // Each resource's state when the provider reads it: the backend leaves it there
   struct States
   {
      D3D12_RESOURCE_STATES depth = D3D12_RESOURCE_STATE_COMMON;
      D3D12_RESOURCE_STATES motion_vectors = D3D12_RESOURCE_STATE_COMMON;
      D3D12_RESOURCE_STATES hudless = D3D12_RESOURCE_STATE_COMMON;
      D3D12_RESOURCE_STATES ui = D3D12_RESOURCE_STATE_COMMON;
   } states;
   bool hdr = false;
};

// ---- Swapchain ----

// The swapchain from the first backend of the user's choice that loads, or an error (S_FALSE when FG isn't selected): DXGI creates it
// then. The backend is released once the game has released the swapchain, at the next creation or with the device.
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(const SwapchainRequest& request);

// ---- Present ----

// Around the real Present of a queue with a session: inputs and latency markers before, the backend's status and the latency sleep after
void BeginPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, const FrameInputs& inputs);
void BeginPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain, bool hdr);
void EndPresent(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
void SuspendSwapchain(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
// A provider switch, at each present it's tried: generation stops, and true once the session has presented a few frames without
// generating, so no interpolation is left in flight. True when `swapchain` has no session.
bool DrainForSwitch(ID3D12CommandQueue* queue, IDXGISwapChain* swapchain);
bool OwnsSwapchain(IDXGISwapChain* swapchain);
std::optional<Type> GetSwapchainType(IDXGISwapChain* swapchain);
void NotifyGameSwapchainReleased(IDXGISwapChain* swapchain);
// A session whose swapchain was released is unloaded now, not at the next creation: XeSS-FG and FSR-FG hold their swapchain, and with it
// the window, until then. For a window that gets a swapchain made without frame generation.
void EndReleasedSession(ID3D12CommandQueue* queue);
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
