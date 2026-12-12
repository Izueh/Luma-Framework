#pragma once

#include <cstdint>

namespace Luma {
namespace Hooks {
namespace D3D11 {
// Requesting a base function also hooks its versioned variants (UpdateSubresource1...).
enum class Function : uint32_t
{
   // ID3D11Device
   CreateBuffer,
   CreateTexture1D,
   CreateTexture2D,
   CreateTexture3D,
   OpenSharedResource,
   CreateShaderResourceView,
   CreateRenderTargetView,
   CreateUnorderedAccessView,
   CreateDepthStencilView,
   CreateSamplerState,
   CreateBlendState,
   CreateInputLayout,
   CreateVertexShader,
   CreateHullShader,
   CreateDomainShader,
   CreateGeometryShader,
   CreateGeometryShaderWithStreamOutput,
   CreatePixelShader,
   CreateComputeShader,
   CreateDeferredContext,

   // ID3D11DeviceContext
   VSSetShader,
   HSSetShader,
   DSSetShader,
   GSSetShader,
   PSSetShader,
   CSSetShader,
   VSSetShaderResources,
   HSSetShaderResources,
   DSSetShaderResources,
   GSSetShaderResources,
   PSSetShaderResources,
   CSSetShaderResources,
   VSSetConstantBuffers,
   HSSetConstantBuffers,
   DSSetConstantBuffers,
   GSSetConstantBuffers,
   PSSetConstantBuffers,
   CSSetConstantBuffers,
   VSSetSamplers,
   HSSetSamplers,
   DSSetSamplers,
   GSSetSamplers,
   PSSetSamplers,
   CSSetSamplers,
   CSSetUnorderedAccessViews,
   OMSetRenderTargets,
   OMSetRenderTargetsAndUnorderedAccessViews,
   RSSetViewports,
   RSSetScissorRects,
   OMSetBlendState,
   OMSetDepthStencilState,
   IASetVertexBuffers,
   IASetIndexBuffer,
   ClearState,
   Map,
   Unmap,
   UpdateSubresource,
   CopyResource,
   CopySubresourceRegion,
   ResolveSubresource,
   ClearRenderTargetView,
   CopyStructureCount,
   ClearDepthStencilView,
   ClearUnorderedAccessViewUint,
   ClearUnorderedAccessViewFloat,
   ClearView,
   Draw,
   DrawInstanced,
   DrawIndexed,
   DrawIndexedInstanced,
   DrawAuto,
   DrawInstancedIndirect,
   DrawIndexedInstancedIndirect,
   Dispatch,
   DispatchIndirect,
   FinishCommandList,
   ExecuteCommandList,
   Flush,

   // ID3D11Texture1D, ID3D11Texture2D(1), ID3D11Texture3D(1)
   GetTextureDesc,
   // ID3D11Buffer, ID3D11Texture2D
   ResourcePool,

   Count,
};
} // namespace D3D11
} // namespace Hooks
} // namespace Luma
