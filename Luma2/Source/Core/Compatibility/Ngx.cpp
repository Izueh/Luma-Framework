#include "Compatibility/CompatibilityInternal.hpp"

#include <array>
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
namespace Ngx {
namespace {
// DLSS create flags from nvsdk_ngx_defs.h.
constexpr int NGX_DLSS_FLAG_IS_HDR = 1 << 0;
constexpr int NGX_DLSS_FLAG_AUTO_EXPOSURE = 1 << 6;

int ApplyNgxDlssCreateFlags(int flags, const SrOptions& opts)
{
   if (opts.force_hdr.has_value())
   {
      if (*opts.force_hdr)
         flags |= NGX_DLSS_FLAG_IS_HDR;
      else
         flags &= ~NGX_DLSS_FLAG_IS_HDR;
   }
   if (opts.force_auto_exposure.has_value())
   {
      if (*opts.force_auto_exposure)
         flags |= NGX_DLSS_FLAG_AUTO_EXPOSURE;
      else
         flags &= ~NGX_DLSS_FLAG_AUTO_EXPOSURE;
   }
   return flags;
}

using NgxResult = uint32_t;
constexpr NgxResult NGX_RESULT_SUCCESS = 0x1;
constexpr int NGX_FEATURE_SUPER_SAMPLING = 1;
constexpr int NGX_FEATURE_FRAME_GENERATION = 12;

constexpr const char* PARAM_DLSS_CREATE_FLAGS = "DLSS.Feature.Create.Flags";
constexpr const char* PARAM_PRE_EXPOSURE = "DLSS.Pre.Exposure";
constexpr const char* PARAM_HINT_PRESET_DLAA = "DLSS.Hint.Render.Preset.DLAA";
constexpr const char* PARAM_HINT_PRESET_QUALITY = "DLSS.Hint.Render.Preset.Quality";
constexpr const char* PARAM_HINT_PRESET_BALANCED = "DLSS.Hint.Render.Preset.Balanced";
constexpr const char* PARAM_HINT_PRESET_PERFORMANCE = "DLSS.Hint.Render.Preset.Performance";
constexpr const char* PARAM_HINT_PRESET_ULTRA_PERFORMANCE = "DLSS.Hint.Render.Preset.UltraPerformance";
constexpr const char* PARAM_HINT_PRESET_ULTRA_QUALITY = "DLSS.Hint.Render.Preset.UltraQuality";

constexpr std::array<const char*, 9> RESOURCE_PARAMS = {
   "Color",
   "Output",
   "Depth",
   "MotionVectors",
   "ExposureTexture",
   "TransparencyMask",
   "DLSS.Input.Bias.Current.Color.Mask",
   "HUDLessColor",
   "UIColor",
};

// ABI-exact NVSDK_NGX_Parameter vtable (nvsdk_ngx_params.h) so the shim works without LUMA_USE_NGX
struct NgxParameter
{
   virtual void Set(const char* name, unsigned long long value) = 0;
   virtual void Set(const char* name, float value) = 0;
   virtual void Set(const char* name, double value) = 0;
   virtual void Set(const char* name, unsigned int value) = 0;
   virtual void Set(const char* name, int value) = 0;
   virtual void SetD3D11(const char* name, void* value) = 0;
   virtual void SetD3D12(const char* name, void* value) = 0;
   virtual void Set(const char* name, void* value) = 0;

   virtual NgxResult Get(const char* name, unsigned long long* out) const = 0;
   virtual NgxResult Get(const char* name, float* out) const = 0;
   virtual NgxResult Get(const char* name, double* out) const = 0;
   virtual NgxResult Get(const char* name, unsigned int* out) const = 0;
   virtual NgxResult Get(const char* name, int* out) const = 0;
   virtual NgxResult GetD3D11(const char* name, void** out) const = 0;
   virtual NgxResult GetD3D12(const char* name, void** out) const = 0;
   virtual NgxResult Get(const char* name, void** out) const = 0;

   virtual void Reset() = 0;
};

using CreateFeatureD3D11Fn = NgxResult(__cdecl*)(void* context, int feature_id, NgxParameter* params, void** out_handle);
using EvaluateFeatureD3D11Fn = NgxResult(__cdecl*)(void* context, const void* handle, const NgxParameter* params, void* callback);
using CreateFeatureD3D12Fn = NgxResult(__cdecl*)(void* cmd_list, int feature_id, NgxParameter* params, void** out_handle);
using EvaluateFeatureD3D12Fn = NgxResult(__cdecl*)(void* cmd_list, const void* handle, const NgxParameter* params, void* callback);

CreateFeatureD3D11Fn original_create_d3d11 = nullptr;
EvaluateFeatureD3D11Fn original_evaluate_d3d11 = nullptr;
CreateFeatureD3D12Fn original_create_d3d12 = nullptr;
EvaluateFeatureD3D12Fn original_evaluate_d3d12 = nullptr;

std::atomic<bool> hooked = false;
std::atomic<bool> logged_hdr_override = false;

void ApplyCreateOverrides(int feature_id, NgxParameter* params)
{
   if (!params)
      return;
   if (feature_id == NGX_FEATURE_FRAME_GENERATION)
   {
      RecordNativeFgActive("DLSS-G (NGX)");
      return;
   }
   if (feature_id != NGX_FEATURE_SUPER_SAMPLING)
      return;

   SrOptions effective;
   effective.force_hdr = GetForceHdr();
   effective.force_auto_exposure = GetForceAutoExposure();
   effective.force_render_preset = GetForceRenderPreset();

   if (effective.force_hdr.has_value() || effective.force_auto_exposure.has_value())
   {
      int flags = 0;
      params->Get(PARAM_DLSS_CREATE_FLAGS, &flags);
      const int updated = ApplyNgxDlssCreateFlags(flags, effective);
      if (updated != flags)
      {
         params->Set(PARAM_DLSS_CREATE_FLAGS, updated);
         if (effective.force_hdr.has_value())
         {
            RecordHdrOverride();
            if (!logged_hdr_override.exchange(true, std::memory_order_relaxed))
               Log::Info("Compatibility NGX: overrode DLSS create flags 0x{:X} -> 0x{:X} (force_hdr={})", flags, updated, *effective.force_hdr);
         }
      }
   }

   if (effective.force_render_preset.has_value())
   {
      const unsigned int preset = *effective.force_render_preset;
      params->Set(PARAM_HINT_PRESET_DLAA, preset);
      params->Set(PARAM_HINT_PRESET_QUALITY, preset);
      params->Set(PARAM_HINT_PRESET_BALANCED, preset);
      params->Set(PARAM_HINT_PRESET_PERFORMANCE, preset);
      params->Set(PARAM_HINT_PRESET_ULTRA_PERFORMANCE, preset);
      params->Set(PARAM_HINT_PRESET_ULTRA_QUALITY, preset);
   }
}

struct SavedResource
{
   const char* name = nullptr;
   void* original = nullptr;
};

template <bool IsD3D12>
void SwapMirrorsInParams(NgxParameter* params, std::vector<SavedResource>& saved)
{
   if (!params || !ShouldMirrorResources())
      return;
   for (const char* name : RESOURCE_PARAMS)
   {
      void* resource = nullptr;
      const NgxResult res = IsD3D12 ? params->GetD3D12(name, &resource) : params->GetD3D11(name, &resource);
      if (res != NGX_RESULT_SUCCESS || !resource)
         continue;
      void* mirror = IsD3D12 ? D3D12::FindMirrorResource(resource) : D3D11::FindMirrorResource(resource);
      if (mirror && mirror != resource)
      {
         saved.push_back({name, resource});
         if constexpr (IsD3D12)
            params->SetD3D12(name, mirror);
         else
            params->SetD3D11(name, mirror);
      }
   }
   if (!saved.empty())
      RecordMirroredResource(saved.size());
}

template <bool IsD3D12>
void RestoreParams(NgxParameter* params, const std::vector<SavedResource>& saved)
{
   if (!params)
      return;
   for (const SavedResource& entry : saved)
   {
      if constexpr (IsD3D12)
         params->SetD3D12(entry.name, entry.original);
      else
         params->SetD3D11(entry.name, entry.original);
   }
}

NgxResult __cdecl DetourCreateFeatureD3D11(void* context, int feature_id, NgxParameter* params, void** out_handle)
{
   if (!Hooks::Scope::IsActive())
   {
      Hooks::Scope::Guard scope;
      ApplyCreateOverrides(feature_id, params);
   }
   return original_create_d3d11(context, feature_id, params, out_handle);
}

NgxResult __cdecl DetourEvaluateFeatureD3D11(void* context, const void* handle, const NgxParameter* params, void* callback)
{
   if (Hooks::Scope::IsActive() || !params)
      return original_evaluate_d3d11(context, handle, params, callback);

   RecordSrCall();
   auto* mutable_params = const_cast<NgxParameter*>(params);
   std::vector<SavedResource> saved;
   bool pre_exposure_saved = false;
   float original_pre_exposure = 1.f;
   {
      Hooks::Scope::Guard scope;
      SwapMirrorsInParams<false>(mutable_params, saved);
      if (const std::optional<float> pre_exp = GetForcePreExposure())
      {
         if (mutable_params->Get(PARAM_PRE_EXPOSURE, &original_pre_exposure) == NGX_RESULT_SUCCESS)
            pre_exposure_saved = true;
         mutable_params->Set(PARAM_PRE_EXPOSURE, *pre_exp);
      }
   }
   const NgxResult result = original_evaluate_d3d11(context, handle, params, callback);
   if (!saved.empty() || pre_exposure_saved)
   {
      Hooks::Scope::Guard scope;
      RestoreParams<false>(mutable_params, saved);
      if (pre_exposure_saved)
         mutable_params->Set(PARAM_PRE_EXPOSURE, original_pre_exposure);
   }
   return result;
}

NgxResult __cdecl DetourCreateFeatureD3D12(void* cmd_list, int feature_id, NgxParameter* params, void** out_handle)
{
   if (!Hooks::Scope::IsActive())
   {
      Hooks::Scope::Guard scope;
      ApplyCreateOverrides(feature_id, params);
   }
   return original_create_d3d12(cmd_list, feature_id, params, out_handle);
}

NgxResult __cdecl DetourEvaluateFeatureD3D12(void* cmd_list, const void* handle, const NgxParameter* params, void* callback)
{
   if (Hooks::Scope::IsActive() || !params)
      return original_evaluate_d3d12(cmd_list, handle, params, callback);

   RecordSrCall();
   auto* mutable_params = const_cast<NgxParameter*>(params);
   std::vector<SavedResource> saved;
   bool pre_exposure_saved = false;
   float original_pre_exposure = 1.f;
   {
      Hooks::Scope::Guard scope;
      SwapMirrorsInParams<true>(mutable_params, saved);
      if (const std::optional<float> pre_exp = GetForcePreExposure())
      {
         if (mutable_params->Get(PARAM_PRE_EXPOSURE, &original_pre_exposure) == NGX_RESULT_SUCCESS)
            pre_exposure_saved = true;
         mutable_params->Set(PARAM_PRE_EXPOSURE, *pre_exp);
      }
   }
   const NgxResult result = original_evaluate_d3d12(cmd_list, handle, params, callback);
   if (!saved.empty() || pre_exposure_saved)
   {
      Hooks::Scope::Guard scope;
      RestoreParams<true>(mutable_params, saved);
      if (pre_exposure_saved)
         mutable_params->Set(PARAM_PRE_EXPOSURE, original_pre_exposure);
   }
   return result;
}
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive() || !Utils::Strings::EqualsIgnoreCase(name, L"_nvngx.dll"))
      return;
   if (hooked.exchange(true, std::memory_order_acq_rel))
      return;

   HMODULE module = static_cast<HMODULE>(base);
   std::vector<Hooks::Hook> hooks;
   auto add = [&](const char* export_name, const char* label, void* detour, void** original) {
      if (void* address = System::Modules::FindExport(module, export_name))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{address, label}, detour, original});
   };

   add("NVSDK_NGX_D3D11_CreateFeature", "_nvngx.dll!NVSDK_NGX_D3D11_CreateFeature", reinterpret_cast<void*>(&DetourCreateFeatureD3D11),
      reinterpret_cast<void**>(&original_create_d3d11));
   add("NVSDK_NGX_D3D11_EvaluateFeature", "_nvngx.dll!NVSDK_NGX_D3D11_EvaluateFeature", reinterpret_cast<void*>(&DetourEvaluateFeatureD3D11),
      reinterpret_cast<void**>(&original_evaluate_d3d11));
   add("NVSDK_NGX_D3D12_CreateFeature", "_nvngx.dll!NVSDK_NGX_D3D12_CreateFeature", reinterpret_cast<void*>(&DetourCreateFeatureD3D12),
      reinterpret_cast<void**>(&original_create_d3d12));
   add("NVSDK_NGX_D3D12_EvaluateFeature", "_nvngx.dll!NVSDK_NGX_D3D12_EvaluateFeature", reinterpret_cast<void*>(&DetourEvaluateFeatureD3D12),
      reinterpret_cast<void**>(&original_evaluate_d3d12));

   if (!hooks.empty())
   {
      Hooks::Declare(hooks);
      MarkNgxHooked();
      Log::Info("Compatibility: hooked {} NGX exports in _nvngx.dll", hooks.size());
   }
}
} // namespace Ngx
} // namespace Compatibility
} // namespace Luma
