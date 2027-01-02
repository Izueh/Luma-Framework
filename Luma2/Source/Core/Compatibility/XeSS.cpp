#include "Compatibility/CompatibilityInternal.hpp"

#include <atomic>
#include <cstdint>

#include "../../../../Source/External/XeSS/inc/xess/xess_d3d11.h"
#include "../../../../Source/External/XeSS/inc/xess/xess_d3d12.h"
#include "../../../../Source/External/XeSS/inc/xess_fg/xefg_swapchain_d3d12.h"

#include "Compatibility/ModuleHooks.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace XeSS {
namespace {

decltype(&xessD3D11Init) original_d3d11_init = nullptr;
decltype(&xessD3D11Execute) original_d3d11_execute = nullptr;
decltype(&xessD3D12Init) original_d3d12_init = nullptr;
decltype(&xessD3D12Execute) original_d3d12_execute = nullptr;
decltype(&xefgSwapChainSetEnabled) original_fg_set_enabled = nullptr;
decltype(&xefgSwapChainD3D12TagFrameResource) original_fg_tag_resource = nullptr;

std::atomic<bool> d3d11_hooked = false;
std::atomic<bool> d3d12_hooked = false;
std::atomic<bool> fg_hooked = false;

template <typename Params>
xess_result_t Init(xess_context_handle_t context, const Params* params, auto original)
{
   if (Hooks::Scope::IsActive() || !params)
      return original(context, params);

   auto local = *params;
   auto& flags = local.initFlags;
   if (const auto hdr = GetForceHdr())
      flags = *hdr ? flags & ~XESS_INIT_FLAG_LDR_INPUT_COLOR : flags | XESS_INIT_FLAG_LDR_INPUT_COLOR;
   if (const auto exposure = GetForceAutoExposure())
      flags = *exposure ? flags | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE : flags & ~XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
   const auto changed = flags ^ params->initFlags;
   const auto result = original(context, changed ? &local : params);
   if (result == XESS_RESULT_SUCCESS && (changed & XESS_INIT_FLAG_LDR_INPUT_COLOR))
      RecordHdrOverride();
   return result;
}

template <typename Resource>
bool UseMirror(Resource*& resource, auto find_mirror)
{
   if (!resource)
      return false;
   auto* mirror = static_cast<Resource*>(find_mirror(resource));
   if (!mirror || mirror == resource)
      return false;
   resource = mirror;
   return true;
}

template <typename Params>
xess_result_t Execute(const Params* params, auto find_mirror, auto forward)
{
   if (Hooks::Scope::IsActive() || !params)
      return forward(params);
   RecordSrCall();
   auto local = *params;
   uint32_t changed = 0;
   if (ShouldMirrorResources())
   {
      for (auto* field : {&local.pColorTexture, &local.pVelocityTexture, &local.pDepthTexture, &local.pExposureScaleTexture, &local.pResponsivePixelMaskTexture, &local.pOutputTexture})
         changed += UseMirror(*field, find_mirror);
      if (changed)
         RecordMirroredResource(changed);
   }
   const auto exposure = GetForcePreExposure();
   if (exposure)
      local.exposureScale = *exposure;
   return forward(changed || exposure ? &local : params);
}

xess_result_t DetourD3D11Init(xess_context_handle_t context, const xess_d3d11_init_params_t* params)
{
   return Init(context, params, original_d3d11_init);
}

xess_result_t DetourD3D12Init(xess_context_handle_t context, const xess_d3d12_init_params_t* params)
{
   return Init(context, params, original_d3d12_init);
}

xess_result_t DetourD3D11Execute(xess_context_handle_t context, const xess_d3d11_execute_params_t* params)
{
   return Execute(params, D3D11::FindMirrorResource, [&](const auto* input) { return original_d3d11_execute(context, input); });
}

xess_result_t DetourD3D12Execute(xess_context_handle_t context, ID3D12GraphicsCommandList* list, const xess_d3d12_execute_params_t* params)
{
   return Execute(params, D3D12::FindMirrorResource, [&](const auto* input) { return original_d3d12_execute(context, list, input); });
}

xefg_swapchain_result_t DetourFgSetEnabled(xefg_swapchain_handle_t handle, uint32_t enable)
{
   const auto result = original_fg_set_enabled(handle, enable);
   if (!Hooks::Scope::IsActive())
   {
      RecordFgCall();
      if (result == XEFG_SWAPCHAIN_RESULT_SUCCESS && enable)
         RecordNativeFgActive("XeSS-FG");
   }
   return result;
}

xefg_swapchain_result_t DetourFgTagResource(xefg_swapchain_handle_t handle, ID3D12CommandList* list, uint32_t frame, const xefg_swapchain_d3d12_resource_data_t* data)
{
   if (Hooks::Scope::IsActive() || !data)
      return original_fg_tag_resource(handle, list, frame, data);
   RecordFgCall();
   auto local = *data;
   if (ShouldMirrorResources() && UseMirror(local.pResource, D3D12::FindMirrorResource))
   {
      RecordMirroredResource();
      data = &local;
   }
   return original_fg_tag_resource(handle, list, frame, data);
}
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive())
      return;
   ModuleHooks hooks(base);
   if (Utils::Strings::EqualsIgnoreCase(name, L"libxess_dx11.dll") && !d3d11_hooked.exchange(true))
   {
      hooks.Add("xessD3D11Init", &DetourD3D11Init, original_d3d11_init);
      hooks.Add("xessD3D11Execute", &DetourD3D11Execute, original_d3d11_execute);
   }
   else if (Utils::Strings::EqualsIgnoreCase(name, L"libxess.dll") && !d3d12_hooked.exchange(true))
   {
      hooks.Add("xessD3D12Init", &DetourD3D12Init, original_d3d12_init);
      hooks.Add("xessD3D12Execute", &DetourD3D12Execute, original_d3d12_execute);
   }
   else if (Utils::Strings::EqualsIgnoreCase(name, L"libxess_fg.dll") && !fg_hooked.exchange(true))
   {
      hooks.Add("xefgSwapChainSetEnabled", &DetourFgSetEnabled, original_fg_set_enabled);
      hooks.Add("xefgSwapChainD3D12TagFrameResource", &DetourFgTagResource, original_fg_tag_resource);
      if (const size_t declared = hooks.Declare())
      {
         MarkXeSSFgHooked();
         Log::Info("Compatibility: declared {} XeSS-FG exports", declared);
      }
      return;
   }
   if (const size_t declared = hooks.Declare())
   {
      MarkXeSSHooked();
      Log::Info("Compatibility: declared {} XeSS exports", declared);
   }
}
} // namespace XeSS
} // namespace Compatibility
} // namespace Luma
