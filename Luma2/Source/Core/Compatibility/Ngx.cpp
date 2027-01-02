#include "Compatibility/CompatibilityInternal.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include <d3d11.h>
#include <d3d12.h>
#include <intrin.h>
#include <wrl/client.h>

// The bundled ABI is also used in builds without a managed NGX provider.
#define NGX_ENABLE_DEPRECATED_SHUTDOWN
#include "../../../../Source/External/NGX/nvsdk_ngx.h"
#undef NGX_ENABLE_DEPRECATED_SHUTDOWN

#include "Compatibility/ModuleHooks.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace Ngx {
namespace {

using Result = NVSDK_NGX_Result;
using Parameters = NVSDK_NGX_Parameter;
using Handle = NVSDK_NGX_Handle;
using Feature = NVSDK_NGX_Feature;
constexpr auto SUCCESS = NVSDK_NGX_Result_Success;
constexpr auto FLAGS = NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags;
constexpr auto PRE_EXPOSURE = NVSDK_NGX_Parameter_DLSS_Pre_Exposure;
constexpr std::array PRESETS = {
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,
};
constexpr std::array RESOURCES = {
   NVSDK_NGX_Parameter_Color,
   NVSDK_NGX_Parameter_Output,
   NVSDK_NGX_Parameter_Depth,
   NVSDK_NGX_Parameter_MotionVectors,
   NVSDK_NGX_Parameter_ExposureTexture,
   NVSDK_NGX_Parameter_TransparencyMask,
   NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
};

std::atomic<bool> hooked = false;
std::atomic<bool> logged_hdr_override = false;

// A parameter block can be reused across features. Only change fields we can restore.
template <typename T, size_t N>
struct Changes
{
   Parameters& params;
   std::array<std::pair<const char*, T>, N> saved = {};
   size_t count = 0;

   void Set(const char* key, T original, T replacement)
   {
      if (replacement == original)
         return;
      saved[count++] = {key, original};
      params.Set(key, replacement);
   }

   ~Changes()
   {
      while (count)
      {
         const auto& [key, value] = saved[--count];
         params.Set(key, value);
      }
   }
};

Result CreateSuperSampling(Parameters& params, Handle** out, auto&& create)
{
   Changes<int, 1> flags{params};
   Changes<unsigned int, PRESETS.size()> presets{params};
   const auto hdr = GetForceHdr();
   const auto exposure = GetForceAutoExposure();
   int original = 0;
   int updated = 0;
   if ((hdr || exposure) && params.Get(FLAGS, &original) == SUCCESS)
   {
      updated = original;
      if (hdr)
         updated = *hdr ? updated | NVSDK_NGX_DLSS_Feature_Flags_IsHDR : updated & ~NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
      if (exposure)
         updated = *exposure ? updated | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure : updated & ~NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
      flags.Set(FLAGS, original, updated);
   }
   if (const auto preset = GetForceRenderPreset())
   {
      for (const char* key : PRESETS)
      {
         unsigned int value = 0;
         if (params.Get(key, &value) == SUCCESS)
            presets.Set(key, value, *preset);
      }
   }
   const Result result = create();
   if (result == SUCCESS && *out && flags.count && ((original ^ updated) & NVSDK_NGX_DLSS_Feature_Flags_IsHDR))
   {
      RecordHdrOverride();
      if (!logged_hdr_override.exchange(true, std::memory_order_relaxed))
         Log::Info("Compatibility NGX: DLSS created with flags 0x{:X} -> 0x{:X}", original, updated);
   }
   return result;
}

template <typename Resource>
Result EvaluateSuperSampling(Parameters& params, auto find_mirror, auto&& evaluate)
{
   Changes<Resource*, RESOURCES.size()> resources{params};
   Changes<float, 1> exposure{params};
   if (ShouldMirrorResources())
   {
      for (const char* key : RESOURCES)
      {
         Resource* value = nullptr;
         if (params.Get(key, &value) == SUCCESS && value)
            if (auto* mirror = static_cast<Resource*>(find_mirror(value)))
               resources.Set(key, value, mirror);
      }
      if (resources.count)
         RecordMirroredResource(resources.count);
   }
   if (const auto override_value = GetForcePreExposure())
   {
      float value = 0;
      if (params.Get(PRE_EXPOSURE, &value) == SUCCESS)
         exposure.Set(PRE_EXPOSURE, value, *override_value);
   }
   RecordSrCall();
   return evaluate();
}

void GetDevice(ID3D11DeviceContext* context, Microsoft::WRL::ComPtr<ID3D11Device>& device)
{
   context->GetDevice(&device);
}

void GetDevice(ID3D12GraphicsCommandList* list, Microsoft::WRL::ComPtr<ID3D12Device>& device)
{
   if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
      device.Reset();
}

template <typename Context, typename Device, typename Resource, auto FindMirror>
struct Adapter
{
   using CreateFn = Result(NVSDK_CONV*)(Context*, Feature, Parameters*, Handle**);
   using EvaluateFn = Result(NVSDK_CONV*)(Context*, const Handle*, const Parameters*, PFN_NVSDK_NGX_ProgressCallback);
   inline static CreateFn create = nullptr;
   inline static EvaluateFn evaluate = nullptr;
   inline static Result(NVSDK_CONV* release)(Handle*) = nullptr;
   inline static Result(NVSDK_CONV* shutdown)() = nullptr;
   inline static Result(NVSDK_CONV* shutdown_device)(Device*) = nullptr;

   struct Instance
   {
      Device* device;
      Parameters* params;
   };

   // Borrowed identities only. Never hold this lock across a driver or SDK call.
   inline static std::mutex mutex;
   inline static std::unordered_map<const Handle*, Instance> instances;

   static Result NVSDK_CONV Create(Context* context, Feature feature, Parameters* params, Handle** out)
   {
      const auto forward = [&] { return create(context, feature, params, out); };
      const bool sr = feature == NVSDK_NGX_Feature_SuperSampling;
      const bool fg = feature == NVSDK_NGX_Feature_FrameGeneration;
      const bool native = (sr || fg) && context && params && out && !Hooks::Scope::IsActive() && IsGameCaller(_ReturnAddress());
      Microsoft::WRL::ComPtr<Device> device;
      if (native)
      {
         Hooks::Scope::Guard scope;
         GetDevice(context, device);
      }
      const Result result = device && sr ? CreateSuperSampling(*params, out, forward) : forward();
      if (result != SUCCESS || !out || !*out)
         return result;

      // Reused handles must lose their previous ownership even for unrelated features.
      {
         std::scoped_lock lock(mutex);
         if (device && sr && release)
            instances.insert_or_assign(*out, Instance{device.Get(), params});
         else
            instances.erase(*out);
      }
      if (device && fg)
      {
         RecordFgCall();
         RecordNativeFgActive("DLSS-G (NGX)");
      }
      return result;
   }

   static Result NVSDK_CONV Evaluate(Context* context, const Handle* handle, const Parameters* params, PFN_NVSDK_NGX_ProgressCallback callback)
   {
      const auto forward = [&] { return evaluate(context, handle, params, callback); };
      if (!context || !params || !handle || Hooks::Scope::IsActive())
         return forward();
      Instance instance = {};
      {
         std::scoped_lock lock(mutex);
         if (const auto it = instances.find(handle); it != instances.end())
            instance = it->second;
      }
      // Evaluation accepts const parameters. Only the same mutable block seen at creation can be edited.
      Microsoft::WRL::ComPtr<Device> device;
      if (params != instance.params)
         return forward();
      {
         Hooks::Scope::Guard scope;
         GetDevice(context, device);
      }
      if (device.Get() != instance.device)
         return forward();
      return EvaluateSuperSampling<Resource>(*instance.params, FindMirror, forward);
   }

   static Result NVSDK_CONV Release(Handle* handle)
   {
      const auto result = release(handle);
      if (result == SUCCESS)
      {
         std::scoped_lock lock(mutex);
         instances.erase(handle);
      }
      return result;
   }

   static Result NVSDK_CONV Shutdown()
   {
      const auto result = shutdown();
      if (result == SUCCESS)
      {
         std::scoped_lock lock(mutex);
         instances.clear();
      }
      return result;
   }

   static Result NVSDK_CONV ShutdownDevice(Device* device)
   {
      const auto result = shutdown_device(device);
      if (result == SUCCESS)
      {
         std::scoped_lock lock(mutex);
         std::erase_if(instances, [&](const auto& item) { return item.second.device == device; });
      }
      return result;
   }
};

using D11 = Adapter<ID3D11DeviceContext, ID3D11Device, ID3D11Resource, D3D11::FindMirrorResource>;
using D12 = Adapter<ID3D12GraphicsCommandList, ID3D12Device, ID3D12Resource, D3D12::FindMirrorResource>;
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive() || !Utils::Strings::EqualsIgnoreCase(name, L"_nvngx.dll"))
      return;
   if (hooked.exchange(true, std::memory_order_acq_rel))
      return;

   ModuleHooks hooks(base);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_CreateFeature)>("NVSDK_NGX_D3D11_CreateFeature", &D11::Create, D11::create);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_EvaluateFeature)>("NVSDK_NGX_D3D11_EvaluateFeature", &D11::Evaluate, D11::evaluate);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_ReleaseFeature)>("NVSDK_NGX_D3D11_ReleaseFeature", &D11::Release, D11::release);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_Shutdown)>("NVSDK_NGX_D3D11_Shutdown", &D11::Shutdown, D11::shutdown);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_Shutdown1)>("NVSDK_NGX_D3D11_Shutdown1", &D11::ShutdownDevice, D11::shutdown_device);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_CreateFeature)>("NVSDK_NGX_D3D12_CreateFeature", &D12::Create, D12::create);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_EvaluateFeature)>("NVSDK_NGX_D3D12_EvaluateFeature", &D12::Evaluate, D12::evaluate);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_ReleaseFeature)>("NVSDK_NGX_D3D12_ReleaseFeature", &D12::Release, D12::release);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_Shutdown)>("NVSDK_NGX_D3D12_Shutdown", &D12::Shutdown, D12::shutdown);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_Shutdown1)>("NVSDK_NGX_D3D12_Shutdown1", &D12::ShutdownDevice, D12::shutdown_device);
   if (const size_t declared = hooks.Declare())
   {
      MarkNgxHooked();
      Log::Info("Compatibility: declared {} NGX exports in _nvngx.dll", declared);
   }
}
} // namespace Ngx
} // namespace Compatibility
} // namespace Luma
