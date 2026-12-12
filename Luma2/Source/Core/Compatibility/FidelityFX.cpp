#include "Compatibility/CompatibilityInternal.hpp"

#include <atomic>
#include <cstdint>
#include <vector>

#include <Windows.h>

#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace FidelityFX {
namespace {
// Create flags from ffx_upscale.h.
constexpr uint32_t FFX_UPSCALE_FLAG_HDR = 1u << 0;
constexpr uint32_t FFX_UPSCALE_FLAG_AUTO_EXPOSURE = 1u << 5;

uint32_t ApplyFfxUpscaleCreateFlags(uint32_t flags, const SrOptions& opts)
{
   if (opts.force_hdr.has_value())
   {
      if (*opts.force_hdr)
         flags |= FFX_UPSCALE_FLAG_HDR;
      else
         flags &= ~FFX_UPSCALE_FLAG_HDR;
   }
   if (opts.force_auto_exposure.has_value())
   {
      if (*opts.force_auto_exposure)
         flags |= FFX_UPSCALE_FLAG_AUTO_EXPOSURE;
      else
         flags &= ~FFX_UPSCALE_FLAG_AUTO_EXPOSURE;
   }
   return flags;
}

using FfxReturnCode = uint32_t;
using FfxContext = void*;
using FfxStructType = uint64_t;

constexpr FfxStructType FFX_CREATE_CONTEXT_DESC_TYPE_UPSCALE = 0x00010000u;
constexpr FfxStructType FFX_DISPATCH_DESC_TYPE_UPSCALE = 0x00010001u;
constexpr FfxStructType FFX_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION = 0x00020001u;
constexpr FfxStructType FFX_CONFIGURE_DESC_TYPE_FRAMEGENERATION = 0x00020002u;
constexpr FfxStructType FFX_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE = 0x00020005u;

struct FfxApiHeader
{
   FfxStructType type;
   FfxApiHeader* pNext;
};

struct FfxApiDimensions2D
{
   uint32_t width;
   uint32_t height;
};

struct FfxApiFloatCoords2D
{
   float x;
   float y;
};

struct FfxApiResourceDescription
{
   uint32_t type;
   uint32_t format;
   uint32_t width;
   uint32_t height;
   uint32_t depth;
   uint32_t mipCount;
   uint32_t flags;
   uint32_t usage;
};

struct FfxApiResource
{
   void* resource;
   FfxApiResourceDescription description;
   uint32_t state;
};

struct FfxCreateContextDescUpscale
{
   FfxApiHeader header;
   uint32_t flags;
   FfxApiDimensions2D maxRenderSize;
   FfxApiDimensions2D maxUpscaleSize;
   void* fpMessage;
};

struct FfxDispatchDescUpscale
{
   FfxApiHeader header;
   void* commandList;
   FfxApiResource color;
   FfxApiResource depth;
   FfxApiResource motionVectors;
   FfxApiResource exposure;
   FfxApiResource reactive;
   FfxApiResource transparencyAndComposition;
   FfxApiResource output;
   FfxApiFloatCoords2D jitterOffset;
   FfxApiFloatCoords2D motionVectorScale;
   FfxApiDimensions2D renderSize;
   FfxApiDimensions2D upscaleSize;
   bool enableSharpening;
   float sharpness;
   float frameTimeDelta;
   float preExposure;
};

struct FfxConfigureDescFrameGeneration
{
   FfxApiHeader header;
   void* swapChain;
   void* presentCallback;
   void* presentCallbackUserContext;
   void* frameGenerationCallback;
   void* frameGenerationCallbackUserContext;
   bool frameGenerationEnabled;
   bool allowAsyncWorkloads;
   FfxApiResource HUDLessColor;
};

struct FfxDispatchDescFrameGenerationPrepare
{
   FfxApiHeader header;
   uint64_t frameID;
   uint32_t flags;
   void* commandList;
   FfxApiDimensions2D renderSize;
   FfxApiFloatCoords2D jitterOffset;
   FfxApiFloatCoords2D motionVectorScale;
   float frameTimeDelta;
   bool unusedReset;
   float cameraNear;
   float cameraFar;
   float cameraFovAngleVertical;
   float viewSpaceToMetersFactor;
   FfxApiResource depth;
   FfxApiResource motionVectors;
};

using FfxCreateContextFn = FfxReturnCode(__cdecl*)(FfxContext* context, FfxApiHeader* desc, const void* mem_cb);
using FfxConfigureFn = FfxReturnCode(__cdecl*)(FfxContext* context, const FfxApiHeader* desc);
using FfxDispatchFn = FfxReturnCode(__cdecl*)(FfxContext* context, const FfxApiHeader* desc);

FfxCreateContextFn original_create_context = nullptr;
FfxConfigureFn original_configure = nullptr;
FfxDispatchFn original_dispatch = nullptr;

std::atomic<bool> hooked = false;
std::atomic<bool> logged_hdr_override = false;

struct SavedPointer
{
   void** slot = nullptr;
   void* original = nullptr;
};

void TrySwapResource(FfxApiResource& res, std::vector<SavedPointer>& saved)
{
   if (!res.resource)
      return;
   void* mirror = D3D12::FindMirrorResource(res.resource);
   if (mirror && mirror != res.resource)
   {
      saved.push_back({&res.resource, res.resource});
      res.resource = mirror;
   }
}

FfxReturnCode __cdecl DetourCreateContext(FfxContext* context, FfxApiHeader* desc, const void* mem_cb)
{
   if (Hooks::Scope::IsActive() || !desc)
      return original_create_context(context, desc, mem_cb);

   struct SavedFlags
   {
      uint32_t* slot = nullptr;
      uint32_t original = 0;
   };

   std::vector<SavedFlags> saved_flags;

   {
      Hooks::Scope::Guard scope;
      SrOptions effective;
      effective.force_hdr = GetForceHdr();
      effective.force_auto_exposure = GetForceAutoExposure();

      for (FfxApiHeader* cur = desc; cur != nullptr; cur = cur->pNext)
      {
         if (cur->type == FFX_CREATE_CONTEXT_DESC_TYPE_UPSCALE)
         {
            auto* upscale = reinterpret_cast<FfxCreateContextDescUpscale*>(cur);
            const uint32_t updated = ApplyFfxUpscaleCreateFlags(upscale->flags, effective);
            if (updated != upscale->flags)
            {
               saved_flags.push_back({&upscale->flags, upscale->flags});
               upscale->flags = updated;
               if (effective.force_hdr.has_value())
               {
                  RecordHdrOverride();
                  if (!logged_hdr_override.exchange(true, std::memory_order_relaxed))
                     Log::Info("Compatibility FFX: overrode upscale create flags 0x{:X} -> 0x{:X} (force_hdr={})", saved_flags.back().original, updated,
                        *effective.force_hdr);
               }
            }
         }
         else if (cur->type == FFX_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION)
         {
            RecordNativeFgActive("FSR FG (ffx_api)");
         }
      }
   }

   const FfxReturnCode result = original_create_context(context, desc, mem_cb);
   for (const SavedFlags& entry : saved_flags)
      *entry.slot = entry.original;
   return result;
}

FfxReturnCode __cdecl DetourConfigure(FfxContext* context, const FfxApiHeader* desc)
{
   if (Hooks::Scope::IsActive() || !desc)
      return original_configure(context, desc);

   std::vector<SavedPointer> saved;
   {
      Hooks::Scope::Guard scope;
      const bool mirror_on = ShouldMirrorResources();
      for (auto* cur = const_cast<FfxApiHeader*>(desc); cur != nullptr; cur = cur->pNext)
      {
         if (cur->type == FFX_CONFIGURE_DESC_TYPE_FRAMEGENERATION)
         {
            auto* fg = reinterpret_cast<FfxConfigureDescFrameGeneration*>(cur);
            RecordFgCall();
            if (fg->frameGenerationEnabled)
               RecordNativeFgActive("FSR FG (ffx_api)");
            if (mirror_on)
               TrySwapResource(fg->HUDLessColor, saved);
         }
      }
      if (!saved.empty())
         RecordMirroredResource(saved.size());
   }

   const FfxReturnCode result = original_configure(context, desc);
   for (const SavedPointer& entry : saved)
      *entry.slot = entry.original;
   return result;
}

FfxReturnCode __cdecl DetourDispatch(FfxContext* context, const FfxApiHeader* desc)
{
   if (Hooks::Scope::IsActive() || !desc)
      return original_dispatch(context, desc);

   std::vector<SavedPointer> saved;
   float* saved_pre_exposure_slot = nullptr;
   float saved_pre_exposure_value = 1.f;

   {
      Hooks::Scope::Guard scope;
      const bool mirror_on = ShouldMirrorResources();
      const std::optional<float> pre_exp = GetForcePreExposure();

      for (auto* cur = const_cast<FfxApiHeader*>(desc); cur != nullptr; cur = cur->pNext)
      {
         if (cur->type == FFX_DISPATCH_DESC_TYPE_UPSCALE)
         {
            auto* upscale = reinterpret_cast<FfxDispatchDescUpscale*>(cur);
            RecordSrCall();
            if (mirror_on)
            {
               TrySwapResource(upscale->color, saved);
               TrySwapResource(upscale->depth, saved);
               TrySwapResource(upscale->motionVectors, saved);
               TrySwapResource(upscale->exposure, saved);
               TrySwapResource(upscale->reactive, saved);
               TrySwapResource(upscale->transparencyAndComposition, saved);
               TrySwapResource(upscale->output, saved);
            }
            if (pre_exp.has_value())
            {
               saved_pre_exposure_slot = &upscale->preExposure;
               saved_pre_exposure_value = upscale->preExposure;
               upscale->preExposure = *pre_exp;
            }
         }
         else if (cur->type == FFX_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE)
         {
            auto* prep = reinterpret_cast<FfxDispatchDescFrameGenerationPrepare*>(cur);
            RecordFgCall();
            if (mirror_on)
            {
               TrySwapResource(prep->depth, saved);
               TrySwapResource(prep->motionVectors, saved);
            }
         }
      }
      if (!saved.empty())
         RecordMirroredResource(saved.size());
   }

   const FfxReturnCode result = original_dispatch(context, desc);
   for (const SavedPointer& entry : saved)
      *entry.slot = entry.original;
   if (saved_pre_exposure_slot)
      *saved_pre_exposure_slot = saved_pre_exposure_value;
   return result;
}
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive() || !Utils::Strings::EqualsIgnoreCase(name, L"amd_fidelityfx_loader_dx12.dll"))
      return;
   if (hooked.exchange(true, std::memory_order_acq_rel))
      return;

   HMODULE module = static_cast<HMODULE>(base);
   std::vector<Hooks::Hook> hooks;
   auto add = [&](const char* export_name, const char* label, void* detour, void** original) {
      if (void* address = System::Modules::FindExport(module, export_name))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{address, label}, detour, original});
   };

   add("ffxCreateContext", "amd_fidelityfx_loader_dx12.dll!ffxCreateContext", reinterpret_cast<void*>(&DetourCreateContext),
      reinterpret_cast<void**>(&original_create_context));
   add("ffxConfigure", "amd_fidelityfx_loader_dx12.dll!ffxConfigure", reinterpret_cast<void*>(&DetourConfigure),
      reinterpret_cast<void**>(&original_configure));
   add("ffxDispatch", "amd_fidelityfx_loader_dx12.dll!ffxDispatch", reinterpret_cast<void*>(&DetourDispatch),
      reinterpret_cast<void**>(&original_dispatch));

   if (!hooks.empty())
   {
      Hooks::Declare(hooks);
      MarkFfxHooked();
      Log::Info("Compatibility: hooked {} FidelityFX exports in amd_fidelityfx_loader_dx12.dll", hooks.size());
   }
}
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
