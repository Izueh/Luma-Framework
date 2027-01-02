#include "Draw/DrawModule.hpp"

#include <initializer_list>

namespace Luma {
namespace Draw {
namespace {

Options recorded;
} // namespace

void SetOptions(const Options& options)
{
   recorded = options;
}

Options GetRecorded()
{
   Options groups = recorded;
#if DEVELOPMENT
   groups.viewports = groups.blend = groups.depth = true;
#endif
   return groups;
}

Hooks::D3D11::Functions GetD3D11Functions()
{
   using enum Hooks::D3D11::Function;
   Hooks::D3D11::Functions functions;
   const auto request = [&](std::initializer_list<Hooks::D3D11::Function> requested) {
      for (const Hooks::D3D11::Function function : requested)
         functions.set(size_t(function));
   };
   const Options groups = GetRecorded();
   if (groups.viewports)
      request({RSSetViewports, RSSetScissorRects});
   if (groups.blend)
      request({OMSetBlendState});
   if (groups.depth)
      request({OMSetDepthStencilState});
   if (groups.pipeline_state_readback)
      request({VSGetShader, HSGetShader, DSGetShader, GSGetShader, PSGetShader, CSGetShader,
         VSGetShaderResources, HSGetShaderResources, DSGetShaderResources, GSGetShaderResources, PSGetShaderResources, CSGetShaderResources,
         VSGetSamplers, HSGetSamplers, DSGetSamplers, GSGetSamplers, PSGetSamplers, CSGetSamplers,
         CSGetUnorderedAccessViews, OMGetRenderTargets, OMGetRenderTargetsAndUnorderedAccessViews});
   if (groups.Any() || groups.pipeline_state_readback)
      request({ClearState, FinishCommandList, ExecuteCommandList});
   return functions;
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   if (GetRecorded().viewports)
      functions.set(size_t(SetFixedState));
   return functions;
}
} // namespace Draw
} // namespace Luma
