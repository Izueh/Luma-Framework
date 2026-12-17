#pragma once

#include <stdint.h>
// clang-format on

// clang-format off
#define LUMA_SLOTS(SLOT)                                                \
   SLOT(ID3D11DeviceChild, GetDevice)                                   \
   SLOT(ID3D11Texture1D, GetDesc)                                       \
   SLOT(ID3D11Texture2D, GetDesc)                                       \
   SLOT(ID3D11Texture2D1, GetDesc1)                                     \
   SLOT(ID3D11Buffer, Release)                                          \
   SLOT(ID3D11Texture2D, Release)                                       \
   SLOT(ID3D11Texture3D, GetDesc)                                       \
   SLOT(ID3D11Texture3D1, GetDesc1)                                     \
   SLOT(ID3D11Device, GetFeatureLevel)                                  \
   SLOT(ID3D11Device, CreateBuffer)                                     \
   SLOT(ID3D11Device, CreateTexture1D)                                  \
   SLOT(ID3D11Device, CreateTexture2D)                                  \
   SLOT(ID3D11Device, CreateTexture3D)                                  \
   SLOT(ID3D11Device, CreateShaderResourceView)                         \
   SLOT(ID3D11Device, CreateUnorderedAccessView)                        \
   SLOT(ID3D11Device, CreateRenderTargetView)                           \
   SLOT(ID3D11Device, CreateDepthStencilView)                           \
   SLOT(ID3D11Device, CreateInputLayout)                                \
   SLOT(ID3D11Device, CreateVertexShader)                               \
   SLOT(ID3D11Device, CreateGeometryShader)                             \
   SLOT(ID3D11Device, CreateGeometryShaderWithStreamOutput)             \
   SLOT(ID3D11Device, CreatePixelShader)                                \
   SLOT(ID3D11Device, CreateHullShader)                                 \
   SLOT(ID3D11Device, CreateDomainShader)                               \
   SLOT(ID3D11Device, CreateComputeShader)                              \
   SLOT(ID3D11Device, CreateSamplerState)                               \
   SLOT(ID3D11Device, CreateBlendState)                                 \
   SLOT(ID3D11Device1, CreateBlendState1)                               \
   SLOT(ID3D11Device, CreateDeferredContext)                            \
   SLOT(ID3D11Device, OpenSharedResource)                               \
   SLOT(ID3D11Device1, CreateDeferredContext1)                          \
   SLOT(ID3D11Device1, OpenSharedResource1)                             \
   SLOT(ID3D11Device1, OpenSharedResourceByName)                        \
   SLOT(ID3D11Device2, CreateDeferredContext2)                          \
   SLOT(ID3D11Device3, CreateTexture2D1)                                \
   SLOT(ID3D11Device3, CreateTexture3D1)                                \
   SLOT(ID3D11Device3, CreateShaderResourceView1)                       \
   SLOT(ID3D11Device3, CreateUnorderedAccessView1)                      \
   SLOT(ID3D11Device3, CreateRenderTargetView1)                         \
   SLOT(ID3D11Device3, CreateDeferredContext3)                          \
   SLOT(ID3D11DeviceContext, GetDevice)                                 \
   SLOT(ID3D11DeviceContext, VSSetConstantBuffers)                      \
   SLOT(ID3D11DeviceContext, VSGetShader)                              \
   SLOT(ID3D11DeviceContext, HSGetShader)                              \
   SLOT(ID3D11DeviceContext, DSGetShader)                              \
   SLOT(ID3D11DeviceContext, GSGetShader)                              \
   SLOT(ID3D11DeviceContext, PSGetShader)                              \
   SLOT(ID3D11DeviceContext, CSGetShader)                              \
   SLOT(ID3D11DeviceContext, VSGetShaderResources)                     \
   SLOT(ID3D11DeviceContext, HSGetShaderResources)                     \
   SLOT(ID3D11DeviceContext, DSGetShaderResources)                     \
   SLOT(ID3D11DeviceContext, GSGetShaderResources)                     \
   SLOT(ID3D11DeviceContext, PSGetShaderResources)                     \
   SLOT(ID3D11DeviceContext, CSGetShaderResources)                     \
   SLOT(ID3D11DeviceContext, VSGetSamplers)                            \
   SLOT(ID3D11DeviceContext, HSGetSamplers)                            \
   SLOT(ID3D11DeviceContext, DSGetSamplers)                            \
   SLOT(ID3D11DeviceContext, GSGetSamplers)                            \
   SLOT(ID3D11DeviceContext, PSGetSamplers)                            \
   SLOT(ID3D11DeviceContext, CSGetSamplers)                            \
   SLOT(ID3D11DeviceContext, CSGetUnorderedAccessViews)                \
   SLOT(ID3D11DeviceContext, OMGetRenderTargets)                       \
   SLOT(ID3D11DeviceContext, OMGetRenderTargetsAndUnorderedAccessViews)\
   SLOT(ID3D11DeviceContext, PSSetShaderResources)                      \
   SLOT(ID3D11DeviceContext, PSSetShader)                               \
   SLOT(ID3D11DeviceContext, PSSetSamplers)                             \
   SLOT(ID3D11DeviceContext, VSSetShader)                               \
   SLOT(ID3D11DeviceContext, DrawIndexed)                               \
   SLOT(ID3D11DeviceContext, Draw)                                      \
   SLOT(ID3D11DeviceContext, Map)                                       \
   SLOT(ID3D11DeviceContext, Unmap)                                     \
   SLOT(ID3D11DeviceContext, PSSetConstantBuffers)                      \
   SLOT(ID3D11DeviceContext, DrawIndexedInstanced)                      \
   SLOT(ID3D11DeviceContext, DrawInstanced)                             \
   SLOT(ID3D11DeviceContext, GSSetConstantBuffers)                      \
   SLOT(ID3D11DeviceContext, GSSetShader)                               \
   SLOT(ID3D11DeviceContext, VSSetShaderResources)                      \
   SLOT(ID3D11DeviceContext, VSSetSamplers)                             \
   SLOT(ID3D11DeviceContext, GSSetShaderResources)                      \
   SLOT(ID3D11DeviceContext, GSSetSamplers)                             \
   SLOT(ID3D11DeviceContext, OMSetRenderTargets)                        \
   SLOT(ID3D11DeviceContext, OMSetRenderTargetsAndUnorderedAccessViews) \
   SLOT(ID3D11DeviceContext, DrawAuto)                                  \
   SLOT(ID3D11DeviceContext, DrawIndexedInstancedIndirect)              \
   SLOT(ID3D11DeviceContext, DrawInstancedIndirect)                     \
   SLOT(ID3D11DeviceContext, Dispatch)                                  \
   SLOT(ID3D11DeviceContext, DispatchIndirect)                          \
   SLOT(ID3D11DeviceContext, RSSetViewports)                            \
   SLOT(ID3D11DeviceContext, RSSetScissorRects)                         \
   SLOT(ID3D11DeviceContext, OMSetBlendState)                           \
   SLOT(ID3D11DeviceContext, OMSetDepthStencilState)                    \
   SLOT(ID3D11DeviceContext, IASetVertexBuffers)                        \
   SLOT(ID3D11DeviceContext, IASetIndexBuffer)                          \
   SLOT(ID3D11DeviceContext, CopySubresourceRegion)                     \
   SLOT(ID3D11DeviceContext, CopyResource)                              \
   SLOT(ID3D11DeviceContext, UpdateSubresource)                         \
   SLOT(ID3D11DeviceContext, ClearRenderTargetView)                     \
   SLOT(ID3D11DeviceContext, CopyStructureCount)                        \
   SLOT(ID3D11DeviceContext, ClearUnorderedAccessViewUint)              \
   SLOT(ID3D11DeviceContext, ClearUnorderedAccessViewFloat)             \
   SLOT(ID3D11DeviceContext, ClearDepthStencilView)                     \
   SLOT(ID3D11DeviceContext, ResolveSubresource)                        \
   SLOT(ID3D11DeviceContext, ExecuteCommandList)                        \
   SLOT(ID3D11DeviceContext, HSSetShaderResources)                      \
   SLOT(ID3D11DeviceContext, HSSetShader)                               \
   SLOT(ID3D11DeviceContext, HSSetSamplers)                             \
   SLOT(ID3D11DeviceContext, HSSetConstantBuffers)                      \
   SLOT(ID3D11DeviceContext, DSSetShaderResources)                      \
   SLOT(ID3D11DeviceContext, DSSetShader)                               \
   SLOT(ID3D11DeviceContext, DSSetSamplers)                             \
   SLOT(ID3D11DeviceContext, DSSetConstantBuffers)                      \
   SLOT(ID3D11DeviceContext, CSSetShaderResources)                      \
   SLOT(ID3D11DeviceContext, CSSetUnorderedAccessViews)                 \
   SLOT(ID3D11DeviceContext, CSSetShader)                               \
   SLOT(ID3D11DeviceContext, CSSetSamplers)                             \
   SLOT(ID3D11DeviceContext, CSSetConstantBuffers)                      \
   SLOT(ID3D11DeviceContext, ClearState)                                \
   SLOT(ID3D11DeviceContext, Flush)                                     \
   SLOT(ID3D11DeviceContext, FinishCommandList)                         \
   SLOT(ID3D11DeviceContext1, CopySubresourceRegion1)                   \
   SLOT(ID3D11DeviceContext1, UpdateSubresource1)                       \
   SLOT(ID3D11DeviceContext1, VSSetConstantBuffers1)                    \
   SLOT(ID3D11DeviceContext1, HSSetConstantBuffers1)                    \
   SLOT(ID3D11DeviceContext1, DSSetConstantBuffers1)                    \
   SLOT(ID3D11DeviceContext1, GSSetConstantBuffers1)                    \
   SLOT(ID3D11DeviceContext1, PSSetConstantBuffers1)                    \
   SLOT(ID3D11DeviceContext1, CSSetConstantBuffers1)                    \
   SLOT(ID3D11DeviceContext1, ClearView)                                \
   SLOT(ID3D12CommandQueue, ExecuteCommandLists)                        \
   SLOT(ID3D12DeviceChild, GetDevice)                                   \
   SLOT(ID3D12Resource, GetDesc)                                        \
   SLOT(ID3D12Resource2, GetDesc1)                                      \
   SLOT(ID3D12Resource, Release)                                        \
   SLOT(ID3D12Resource, Map)                                            \
   SLOT(ID3D12Resource, Unmap)                                          \
   SLOT(ID3D12Resource, GetGPUVirtualAddress)                           \
   SLOT(ID3D12Device, GetResourceAllocationInfo)                        \
   SLOT(ID3D12Device4, GetResourceAllocationInfo1)                      \
   SLOT(ID3D12Device8, GetResourceAllocationInfo2)                      \
   SLOT(ID3D12Device12, GetResourceAllocationInfo3)                     \
   SLOT(ID3D12Device, CreateCommandQueue)                               \
   SLOT(ID3D12Device, CreateGraphicsPipelineState)                      \
   SLOT(ID3D12Device, CreateComputePipelineState)                       \
   SLOT(ID3D12Device, CreateRootSignature)                              \
   SLOT(ID3D12Device, CreateDescriptorHeap)                             \
   SLOT(ID3D12DescriptorHeap, GetDesc)                                  \
   SLOT(ID3D12Device, CreateConstantBufferView)                         \
   SLOT(ID3D12Device, CreateShaderResourceView)                         \
   SLOT(ID3D12Device, CreateUnorderedAccessView)                        \
   SLOT(ID3D12Device, CreateRenderTargetView)                           \
   SLOT(ID3D12Device, CreateDepthStencilView)                           \
   SLOT(ID3D12Device, CreateSampler)                                    \
   SLOT(ID3D12Device, CopyDescriptors)                                  \
   SLOT(ID3D12Device, CopyDescriptorsSimple)                               SLOT(ID3D12Device, CreateCommittedResource)                             SLOT(ID3D12Device, CreatePlacedResource)                                SLOT(ID3D12Device, CreateReservedResource)                              SLOT(ID3D12Device4, CreateCommittedResource1)                           SLOT(ID3D12Device4, CreateReservedResource1)                            SLOT(ID3D12Device8, CreateCommittedResource2)                           SLOT(ID3D12Device8, CreatePlacedResource1)                              SLOT(ID3D12Device10, CreateCommittedResource3)                          SLOT(ID3D12Device10, CreatePlacedResource2)                             SLOT(ID3D12Device10, CreateReservedResource2)                        \
   SLOT(ID3D12Device1, CreatePipelineLibrary)                           \
   SLOT(ID3D12Device2, CreatePipelineState)                             \
   SLOT(ID3D12Device5, CreateStateObject)                               \
   SLOT(ID3D12Device7, AddToStateObject)                                \
   SLOT(ID3D12Device14, CreateRootSignatureFromSubobjectInLibrary)      \
   SLOT(ID3D12PipelineLibrary, LoadGraphicsPipeline)                    \
   SLOT(ID3D12PipelineLibrary, LoadComputePipeline)                     \
   SLOT(ID3D12PipelineLibrary1, LoadPipeline)                           \
   SLOT(ID3D12GraphicsCommandList, Reset)                               \
   SLOT(ID3D12GraphicsCommandList, ClearState)                          \
   SLOT(ID3D12GraphicsCommandList4, SetPipelineState1)                  \
   SLOT(ID3D12GraphicsCommandList6, DispatchMesh)                       \
   SLOT(ID3D12GraphicsCommandList, SetPipelineState)                    \
   SLOT(ID3D12GraphicsCommandList, SetGraphicsRootSignature)            \
   SLOT(ID3D12GraphicsCommandList, SetComputeRootSignature)             \
   SLOT(ID3D12GraphicsCommandList, OMSetRenderTargets)                     SLOT(ID3D12GraphicsCommandList, SetDescriptorHeaps)                     SLOT(ID3D12GraphicsCommandList, SetGraphicsRootDescriptorTable)         SLOT(ID3D12GraphicsCommandList, SetComputeRootDescriptorTable)          SLOT(ID3D12GraphicsCommandList, SetGraphicsRoot32BitConstant)           SLOT(ID3D12GraphicsCommandList, SetComputeRoot32BitConstant)            SLOT(ID3D12GraphicsCommandList, SetGraphicsRoot32BitConstants)          SLOT(ID3D12GraphicsCommandList, SetComputeRoot32BitConstants)           SLOT(ID3D12GraphicsCommandList, SetGraphicsRootConstantBufferView)      SLOT(ID3D12GraphicsCommandList, SetComputeRootConstantBufferView)       SLOT(ID3D12GraphicsCommandList, SetGraphicsRootShaderResourceView)      SLOT(ID3D12GraphicsCommandList, SetComputeRootShaderResourceView)       SLOT(ID3D12GraphicsCommandList, SetGraphicsRootUnorderedAccessView)     SLOT(ID3D12GraphicsCommandList, SetComputeRootUnorderedAccessView)      SLOT(ID3D12GraphicsCommandList, RSSetViewports)                         SLOT(ID3D12GraphicsCommandList, RSSetScissorRects)                      SLOT(ID3D12GraphicsCommandList, IASetPrimitiveTopology)                 SLOT(ID3D12GraphicsCommandList, OMSetBlendFactor)                       SLOT(ID3D12GraphicsCommandList, OMSetStencilRef)                     \
   SLOT(ID3D12GraphicsCommandList, ResourceBarrier)                     \
   SLOT(ID3D12GraphicsCommandList, CopyResource)                        \
   SLOT(ID3D12GraphicsCommandList, CopyTextureRegion)                   \
   SLOT(ID3D12GraphicsCommandList, CopyBufferRegion)                    \
   SLOT(ID3D12GraphicsCommandList, ResolveSubresource)                  \
   SLOT(ID3D12GraphicsCommandList, ClearRenderTargetView)               \
   SLOT(ID3D12GraphicsCommandList, ClearDepthStencilView)               \
   SLOT(ID3D12GraphicsCommandList, ClearUnorderedAccessViewUint)        \
   SLOT(ID3D12GraphicsCommandList, ClearUnorderedAccessViewFloat)       \
   SLOT(ID3D12GraphicsCommandList, DrawInstanced)                       \
   SLOT(ID3D12GraphicsCommandList, DrawIndexedInstanced)                \
   SLOT(ID3D12GraphicsCommandList, Dispatch)                            \
   SLOT(ID3D12GraphicsCommandList, ExecuteIndirect)                     \
   SLOT(ID3D12GraphicsCommandList, ExecuteBundle)                       \
   SLOT(IDXGIFactory, CreateSwapChain)                                  \
   SLOT(IDXGIFactory2, CreateSwapChainForHwnd)                          \
   SLOT(IDXGIFactory2, CreateSwapChainForCoreWindow)                    \
   SLOT(IDXGIFactory2, CreateSwapChainForComposition)                   \
   SLOT(IDXGISwapChain, AddRef)                                         \
   SLOT(IDXGISwapChain, Release)                                        \
   SLOT(IDXGISwapChain, GetDevice)                                      \
   SLOT(IDXGISwapChain, GetDesc)                                        \
   SLOT(IDXGISwapChain, GetBuffer)                                      \
   SLOT(IDXGISwapChain, Present)                                        \
   SLOT(IDXGISwapChain, SetFullscreenState)                             \
   SLOT(IDXGISwapChain, GetFullscreenState)                             \
   SLOT(IDXGISwapChain, ResizeBuffers)                                  \
   SLOT(IDXGISwapChain1, GetDesc1)                                      \
   SLOT(IDXGISwapChain1, Present1)                                      \
   SLOT(IDXGISwapChain3, SetColorSpace1)                                \
   SLOT(IDXGISwapChain3, CheckColorSpaceSupport)                        \
   SLOT(IDXGISwapChain3, GetCurrentBackBufferIndex)                     \
   SLOT(IDXGISwapChain3, ResizeBuffers1)                                \
   SLOT(IDXGISwapChain4, SetHDRMetaData)                                \
   SLOT(IDXGIOutput6, GetDesc1)
// clang-format on

// The interface versions whose vtables Luma records (see "LUMA_INTERFACE_VERSION")
#define LUMA_VTABLE_INTERFACES(INTERFACE) \
   INTERFACE(IDXGIFactory)                \
   INTERFACE(IDXGIFactory1)               \
   INTERFACE(IDXGIFactory2)               \
   INTERFACE(IDXGIFactory3)               \
   INTERFACE(IDXGIFactory4)               \
   INTERFACE(IDXGIFactory5)               \
   INTERFACE(IDXGIFactory6)               \
   INTERFACE(IDXGIFactory7)               \
   INTERFACE(IDXGISwapChain)              \
   INTERFACE(IDXGISwapChain1)             \
   INTERFACE(IDXGISwapChain2)             \
   INTERFACE(IDXGISwapChain3)             \
   INTERFACE(IDXGISwapChain4)             \
   INTERFACE(IDXGIOutput)                 \
   INTERFACE(IDXGIOutput1)                \
   INTERFACE(IDXGIOutput2)                \
   INTERFACE(IDXGIOutput3)                \
   INTERFACE(IDXGIOutput4)                \
   INTERFACE(IDXGIOutput5)                \
   INTERFACE(IDXGIOutput6)                \
   INTERFACE(ID3D11Device)                \
   INTERFACE(ID3D11Device1)               \
   INTERFACE(ID3D11Device2)               \
   INTERFACE(ID3D11Device3)               \
   INTERFACE(ID3D11Device4)               \
   INTERFACE(ID3D11Device5)               \
   INTERFACE(ID3D11DeviceContext)         \
   INTERFACE(ID3D11DeviceContext1)        \
   INTERFACE(ID3D11DeviceContext2)        \
   INTERFACE(ID3D11DeviceContext3)        \
   INTERFACE(ID3D11DeviceContext4)        \
   INTERFACE(ID3D11DeviceChild)           \
   INTERFACE(ID3D11Buffer)                \
   INTERFACE(ID3D11Texture1D)             \
   INTERFACE(ID3D11Texture2D)             \
   INTERFACE(ID3D11Texture2D1)            \
   INTERFACE(ID3D11Texture3D)             \
   INTERFACE(ID3D11Texture3D1)            \
   INTERFACE(ID3D12Device)                \
   INTERFACE(ID3D12Device1)               \
   INTERFACE(ID3D12Device2)               \
   INTERFACE(ID3D12Device3)               \
   INTERFACE(ID3D12Device4)               \
   INTERFACE(ID3D12Device5)               \
   INTERFACE(ID3D12Device6)               \
   INTERFACE(ID3D12Device7)               \
   INTERFACE(ID3D12Device8)               \
   INTERFACE(ID3D12Device9)               \
   INTERFACE(ID3D12Device10)              \
   INTERFACE(ID3D12Device11)              \
   INTERFACE(ID3D12Device12)              \
   INTERFACE(ID3D12Device13)              \
   INTERFACE(ID3D12Device14)              \
   INTERFACE(ID3D12CommandQueue)          \
   INTERFACE(ID3D12CommandAllocator)      \
   INTERFACE(ID3D12GraphicsCommandList)   \
   INTERFACE(ID3D12GraphicsCommandList1)  \
   INTERFACE(ID3D12GraphicsCommandList2)  \
   INTERFACE(ID3D12GraphicsCommandList3)  \
   INTERFACE(ID3D12GraphicsCommandList4)  \
   INTERFACE(ID3D12GraphicsCommandList5)  \
   INTERFACE(ID3D12GraphicsCommandList6)  \
   INTERFACE(ID3D12GraphicsCommandList7)  \
   INTERFACE(ID3D12GraphicsCommandList8)  \
   INTERFACE(ID3D12GraphicsCommandList9)  \
   INTERFACE(ID3D12GraphicsCommandList10) \
   INTERFACE(ID3D12DescriptorHeap)        \
   INTERFACE(ID3D12PipelineLibrary)       \
   INTERFACE(ID3D12PipelineLibrary1)      \
   INTERFACE(ID3D12Fence)                 \
   INTERFACE(ID3D12Fence1)                \
   INTERFACE(ID3D12Resource)              \
   INTERFACE(ID3D12Resource1)             \
   INTERFACE(ID3D12Resource2)
// clang-format on

#ifdef __cplusplus
extern "C"
{
#endif

#define LUMA_DECLARE_SLOT(Interface, Method) extern const uint32_t LumaSlot_##Interface##_##Method;
   LUMA_SLOTS(LUMA_DECLARE_SLOT)
#undef LUMA_DECLARE_SLOT

#define LUMA_DECLARE_METHOD_COUNT(Interface) extern const uint32_t LumaMethodCount_##Interface;
   LUMA_VTABLE_INTERFACES(LUMA_DECLARE_METHOD_COUNT)
#undef LUMA_DECLARE_METHOD_COUNT

#ifdef __cplusplus
}
#endif
