#pragma once

#include <memory>

#include <d3d12.h>

#include "Display/DisplayComposition.hpp"

namespace Luma {
namespace Display {
namespace Composition {
namespace D3D12 {

struct Renderer;

struct RendererDeleter
{
   // Waits for outstanding renderer work before deletion.
   void operator()(Renderer* renderer) const;
};

using RendererPtr = std::unique_ptr<Renderer, RendererDeleter>;

// One per swapchain, bound to its presenting queue; null on failure.
RendererPtr CreateRenderer(ID3D12CommandQueue* queue);
// Before resizing real buffers: wait until this renderer no longer uses them.
bool WaitIdle(Renderer& renderer);
// Allocator key released with the renderer.
uint64_t GetHudlessKey(const Renderer& renderer);

// Inside a Luma scope, on the queue: source in source_state, target in PRESENT; both states restored. Equal source/target uses a copy.
// False without compiled shaders. target_key retains an allocator-owned non-back-buffer target for this work.
bool Compose(Renderer& renderer, ID3D12Resource* source, ID3D12Resource* target, const Pass& pass,
   D3D12_RESOURCE_STATES source_state = D3D12_RESOURCE_STATE_COMMON, uint64_t target_key = 0);
} // namespace D3D12
} // namespace Composition
} // namespace Display
} // namespace Luma
