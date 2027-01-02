#include "Compatibility/CompatibilityInternal.hpp"

#include <atomic>
#include <cstdint>

#include "../../../../Source/External/FidelityFX/ffx_api/ffx_upscale.h"

#include "Compatibility/FidelityFXInternal.hpp"
#include "Compatibility/ModuleHooks.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace FidelityFX {

bool UseMirror(void*& resource)
{
   if (!resource)
      return false;
   void* mirror = D3D12::FindMirrorResource(resource);
   if (!mirror || mirror == resource)
      return false;
   resource = mirror;
   return true;
}

namespace {

PfnFfxCreateContext original_create_context = nullptr;
PfnFfxConfigure original_configure = nullptr;
PfnFfxDispatch original_dispatch = nullptr;
std::atomic<bool> hooked = false;

ffxReturnCode_t DetourCreateContext(ffxContext* context, ffxApiHeader* desc, const ffxAllocationCallbacks* mem_cb)
{
   if (Hooks::Scope::IsActive() || !desc)
      return original_create_context(context, desc, mem_cb);

   if (desc->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE)
   {
      const bool fg = IsFrameGenerationCreate(*desc);
      const auto result = original_create_context(context, desc, mem_cb);
      if (fg && result == FFX_API_RETURN_OK && context && *context)
         RecordNativeFgActive("FSR FG (ffx_api)");
      return result;
   }

   auto& upscale = *reinterpret_cast<ffxCreateContextDescUpscale*>(desc);
   const uint32_t flags = upscale.flags;
   if (const auto hdr = GetForceHdr())
      upscale.flags = *hdr ? flags | FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : flags & ~FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
   if (const auto exposure = GetForceAutoExposure())
      upscale.flags = *exposure ? upscale.flags | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE : upscale.flags & ~FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
   const bool changed_hdr = ((flags ^ upscale.flags) & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE) != 0;
   const auto result = original_create_context(context, desc, mem_cb);
   upscale.flags = flags;
   if (changed_hdr && result == FFX_API_RETURN_OK)
      RecordHdrOverride();
   return result;
}

ffxReturnCode_t DetourConfigure(ffxContext* context, const ffxApiHeader* desc)
{
   if (Hooks::Scope::IsActive() || !desc)
      return original_configure(context, desc);
   return ConfigureFrameGeneration(context, desc, original_configure);
}

ffxReturnCode_t DetourDispatch(ffxContext* context, const ffxApiHeader* desc)
{
   if (Hooks::Scope::IsActive() || !desc)
      return original_dispatch(context, desc);
   if (desc->type != FFX_API_DISPATCH_DESC_TYPE_UPSCALE)
      return DispatchFrameGeneration(context, desc, original_dispatch);

   RecordSrCall();
   const bool mirror = ShouldMirrorResources();
   const auto exposure = GetForcePreExposure();
   if (!mirror && !exposure)
      return original_dispatch(context, desc);

   auto local = *reinterpret_cast<const ffxDispatchDescUpscale*>(desc);
   uint32_t changed = 0;
   if (mirror)
   {
      for (auto* input : {&local.color, &local.depth, &local.motionVectors, &local.exposure, &local.reactive, &local.transparencyAndComposition, &local.output})
         changed += UseMirror(input->resource);
      if (changed)
         RecordMirroredResource(changed);
   }
   if (exposure)
      local.preExposure = *exposure;
   return original_dispatch(context, changed || exposure ? &local.header : desc);
}
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive() || !Utils::Strings::EqualsIgnoreCase(name, L"amd_fidelityfx_loader_dx12.dll"))
      return;
   if (hooked.exchange(true, std::memory_order_acq_rel))
      return;

   ModuleHooks hooks(base);
   hooks.Add("ffxCreateContext", &DetourCreateContext, original_create_context);
   hooks.Add("ffxConfigure", &DetourConfigure, original_configure);
   hooks.Add("ffxDispatch", &DetourDispatch, original_dispatch);
   if (const size_t declared = hooks.Declare())
   {
      MarkFfxHooked();
      Log::Info("Compatibility: declared {} FidelityFX exports in amd_fidelityfx_loader_dx12.dll", declared);
   }
}
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
