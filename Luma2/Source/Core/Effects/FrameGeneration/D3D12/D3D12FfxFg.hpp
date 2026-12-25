#pragma once

#include <array>

#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace FfxFg {

struct State
{
   struct PrepareFrame
   {
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
      std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> inputs;
      uint64_t fence_value = 0;
   };

   void* swapchain_context = nullptr;
   void* generation_context = nullptr;
   IDXGISwapChain1* swapchain = nullptr;
   ID3D12Device* device = nullptr;
   ID3D12CommandQueue* queue = nullptr;
   DXGI_SWAP_CHAIN_DESC1 desc = {};
   Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> prepare_list;
   Microsoft::WRL::ComPtr<ID3D12Fence> prepare_fence;
   std::array<PrepareFrame, 3> prepare_frames;
   Microsoft::WRL::ComPtr<ID3D12Resource> hudless;
   Microsoft::WRL::ComPtr<ID3D12Resource> ui;
   uint64_t prepare_fence_value = 0;
   uint64_t analytical_version = 0;
   uint64_t ml_version = 0;
   uint64_t active_version = 0;
   Math::uint2 max_render_size = {};
   uint32_t context_flags = 0;
   uint32_t last_present_count = 0;
   uint32_t last_error = 0;
   bool prepare_failed = false;
   uint32_t traced_frames = 0;
   bool has_present_count = false;
   DebugView debug_view = DebugView::Off;
   bool reset = true;
   Capabilities capabilities;
};

std::optional<Capabilities> Load(State& state, ID3D12Device* device);
bool Unload(State& state);
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(State& state, const SwapchainRequest& request);
bool TagFrame(State& state, const Config& config, const FrameInputs& inputs, uint64_t frame_id);
bool Suspend(State& state);
uint32_t GetPresentedFrames(State& state);
} // namespace FfxFg
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
