#pragma once

#include <bitset>
#include <cstdint>

#include "Hooks/D3D11Functions.hpp"

namespace Luma {
namespace Hooks {
namespace DXGI {

// The swapchain functions hooked on request. Creation and the game's view of the swapchain are always hooked.
enum class Function : uint32_t
{
   Present,
   ResizeBuffers,
   SetFullscreenState,

   Count,
};

using Functions = std::bitset<size_t(Function::Count)>;
} // namespace DXGI

namespace D3D11 {

using Functions = std::bitset<size_t(Function::Count)>;
} // namespace D3D11

namespace D3D12 {

// The D3D12 functions hooked on request. Device creation, children's GetDevice and ExecuteCommandLists are always hooked. A
// graphics and compute pair (Set*RootSignature) is one function.
enum class Function : uint32_t
{
   // ID3D12Device
   CreatePipelineState, // Graphics, compute, stream, and those a game's pipeline library loads
   CreatePipelineLibrary,
   CreateRootSignature, // And CreateRootSignatureFromSubobjectInLibrary
   CreateStateObject, // And AddToStateObject
   CreateDescriptorHeap,
   CreateView, // Every kind of view and samplers
   CopyDescriptors, // CopyDescriptors and CopyDescriptorsSimple
   CreateResource, // Committed, placed and reserved resources, every version
   GetResourceAllocationInfo, // Every version
   // ID3D12Resource
   GetResourceDesc, // GetDesc and GetDesc1
   ReleaseResource, // Release (for descriptor lifetime gating)
   ResourcePool, // Release, Map, Unmap, GetGPUVirtualAddress

   // ID3D12GraphicsCommandList
   Reset,
   ClearState,
   SetPipelineState, // And SetPipelineState1
   SetRootSignature,
   OMSetRenderTargets,
   SetDescriptorHeaps,
   SetRootArguments, // Tables, root descriptors and constants, graphics and compute
   SetFixedState, // RSSetViewports, RSSetScissorRects, IASetPrimitiveTopology, OMSetBlendFactor, OMSetStencilRef
   ResourceBarrier,
   Copy, // CopyResource, CopyTextureRegion, CopyBufferRegion, ResolveSubresource
   Clear, // ClearRenderTargetView, ClearDepthStencilView, ClearUnorderedAccessViewUint and Float
   Draw, // DrawInstanced, DrawIndexedInstanced, DispatchMesh
   Dispatch,
   ExecuteIndirect,
   ExecuteBundle,

   Count,
};

using Functions = std::bitset<size_t(Function::Count)>;
} // namespace D3D12

namespace Vulkan {

// The Vulkan functions hooked on request. Instance, surface, device, swapchain creation/destruction and QueuePresentKHR are always hooked.
enum class Function : uint32_t
{
   CreateShaderModule,
   CreateGraphicsPipelines,
   CreateComputePipelines,
   CreateImage,
   CreateBuffer,
   CmdDraw,
   CmdDispatch,

   Count,
};

using Functions = std::bitset<size_t(Function::Count)>;
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
