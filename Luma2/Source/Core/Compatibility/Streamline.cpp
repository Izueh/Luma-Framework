#include "Compatibility/CompatibilityInternal.hpp"

#include <atomic>
#include <cstring>
#include <vector>

#include <d3d11.h>
#include <d3d12.h>
#include <intrin.h>
#include <wrl/client.h>

#include "../../../External/Streamline/include/sl.h"
#include "../../../External/Streamline/include/sl_dlss.h"
#include "../../../External/Streamline/include/sl_dlss_g.h"

#include "Compatibility/ModuleHooks.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace Streamline {
namespace {

using Result = sl::Result;
using Viewport = sl::ViewportHandle;
using SetTag = Result(const Viewport&, const sl::ResourceTag*, uint32_t, sl::CommandBuffer*);
PFun_slInit* original_init = nullptr;
PFun_slShutdown* original_shutdown = nullptr;
PFun_slSetD3DDevice* original_set_device = nullptr;
SetTag* original_set_tag = nullptr;
PFun_slSetTagForFrame* original_set_tag_for_frame = nullptr;
PFun_slGetFeatureFunction* original_get_feature_function = nullptr;
std::atomic<PFun_slDLSSSetOptions*> real_dlss_set_options = nullptr;
std::atomic<PFun_slDLSSGSetOptions*> real_dlssg_set_options = nullptr;

std::atomic<bool> hooked = false;
std::atomic<bool> logged_hdr_override = false;
std::atomic<bool> game_session = false;
std::atomic<sl::RenderAPI> device_api = sl::RenderAPI::eCount;

Result DetourInit(const sl::Preferences& preferences, uint64_t version)
{
   const Result result = original_init(preferences, version);
   if (result == Result::eOk)
   {
      device_api = sl::RenderAPI::eCount;
      game_session = !Hooks::Scope::IsActive() && IsGameCaller(_ReturnAddress());
   }
   return result;
}

Result DetourShutdown()
{
   const Result result = original_shutdown();
   if (result == Result::eOk)
   {
      game_session = false;
      device_api = sl::RenderAPI::eCount;
      real_dlss_set_options = nullptr;
      real_dlssg_set_options = nullptr;
   }
   return result;
}

Result DetourSetDevice(void* device)
{
   const Result result = original_set_device(device);
   if (result != Result::eOk)
      return result;

   // Only this export takes a D3D device. A resource tag alone can contain a Vulkan handle.
   sl::RenderAPI api = sl::RenderAPI::eCount;
   if (device && game_session && !Hooks::Scope::IsActive())
   {
      Hooks::Scope::Guard scope;
      auto* object = static_cast<IUnknown*>(device);
      Microsoft::WRL::ComPtr<ID3D12Device> d12;
      Microsoft::WRL::ComPtr<ID3D11Device> d11;
      if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&d12))))
         api = sl::RenderAPI::eD3D12;
      else if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&d11))))
         api = sl::RenderAPI::eD3D11;
   }
   device_api = api;
   return result;
}

template <typename T>
bool KnownLayout(const T& value, size_t version)
{
   return value.structType == T::s_structType && value.structVersion == version;
}

struct TagChanges
{
   std::vector<std::pair<sl::Resource*, void*>> saved;

   ~TagChanges()
   {
      for (auto it = saved.rbegin(); it != saved.rend(); ++it)
         it->first->native = it->second;
   }
};

Result WithMirrors(const sl::ResourceTag* tags, uint32_t count, auto&& forward)
{
   const auto api = device_api.load();
   if (!tags || !count || !game_session || Hooks::Scope::IsActive() ||
      (api != sl::RenderAPI::eD3D11 && api != sl::RenderAPI::eD3D12) || !ShouldMirrorResources())
      return forward();

   // Check stride before walking further. Never modify a partially recognized batch.
   for (uint32_t i = 0; i < count; ++i)
      if (!KnownLayout(tags[i], sl::kStructVersion1) || (tags[i].resource && !KnownLayout(*tags[i].resource, sl::kStructVersion1)))
         return forward();

   TagChanges changes;
   for (uint32_t i = 0; i < count; ++i)
   {
      sl::Resource* resource = tags[i].resource;
      if (!resource || resource->type != sl::ResourceType::eTex2d || !resource->native)
         continue;
      void* mirror = api == sl::RenderAPI::eD3D11 ? D3D11::FindMirrorResource(resource->native) : D3D12::FindMirrorResource(resource->native);
      if (mirror && mirror != resource->native)
      {
         changes.saved.emplace_back(resource, resource->native);
         resource->native = mirror;
      }
   }
   if (!changes.saved.empty())
      RecordMirroredResource(changes.saved.size());
   return forward();
}

Result DetourSetTag(const Viewport& viewport, const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* commands)
{
   return WithMirrors(tags, count, [&] { return original_set_tag(viewport, tags, count, commands); });
}

Result DetourSetTagForFrame(const sl::FrameToken& frame, const Viewport& viewport, const sl::ResourceTag* tags, uint32_t count, sl::CommandBuffer* commands)
{
   return WithMirrors(tags, count, [&] { return original_set_tag_for_frame(frame, viewport, tags, count, commands); });
}

Result DetourDlssSetOptions(const Viewport& viewport, const sl::DLSSOptions& options)
{
   const auto original = real_dlss_set_options.load();
   if (!original)
      return Result::eErrorNotInitialized;
   if (Hooks::Scope::IsActive() || !game_session || !KnownLayout(options, sl::kStructVersion3))
      return original(viewport, options);

   RecordSrCall();
   const auto hdr = GetForceHdr();
   const auto exposure = GetForcePreExposure();
   const auto automatic = GetForceAutoExposure();
   const auto preset = GetForceRenderPreset();
   if (!hdr && !exposure && !automatic && !preset)
      return original(viewport, options);

   auto local = options;
   if (hdr)
      local.colorBuffersHDR = *hdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   if (exposure)
      local.preExposure = *exposure;
   if (automatic)
      local.useAutoExposure = *automatic ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   if (preset)
   {
      local.dlaaPreset = local.qualityPreset = local.balancedPreset = static_cast<sl::DLSSPreset>(*preset);
      local.performancePreset = local.ultraPerformancePreset = local.ultraQualityPreset = static_cast<sl::DLSSPreset>(*preset);
   }
   const auto result = original(viewport, local);
   if (result == Result::eOk && hdr && local.colorBuffersHDR != options.colorBuffersHDR)
   {
      RecordHdrOverride();
      if (!logged_hdr_override.exchange(true))
         Log::Info("Compatibility Streamline: set DLSS colorBuffersHDR to {}", *hdr);
   }
   return result;
}

Result DetourDlssGSetOptions(const Viewport& viewport, const sl::DLSSGOptions& options)
{
   const auto original = real_dlssg_set_options.load();
   if (!original)
      return Result::eErrorNotInitialized;
   const Result result = original(viewport, options);
   if (game_session && !Hooks::Scope::IsActive() && result == Result::eOk && KnownLayout(options, sl::kStructVersion5))
   {
      RecordFgCall();
      if (options.mode > sl::DLSSGMode::eOff && options.mode < sl::DLSSGMode::eCount)
         RecordNativeFgActive("DLSS-G (Streamline)");
   }
   return result;
}

Result DetourGetFeatureFunction(sl::Feature feature, const char* name, void*& function)
{
   const Result result = original_get_feature_function(feature, name, function);
   if (!game_session || Hooks::Scope::IsActive() || result != Result::eOk || !function || !name)
      return result;

   if (feature == sl::kFeatureDLSS && std::strcmp(name, "slDLSSSetOptions") == 0 && function != reinterpret_cast<void*>(&DetourDlssSetOptions))
   {
      real_dlss_set_options = reinterpret_cast<PFun_slDLSSSetOptions*>(function);
      function = reinterpret_cast<void*>(&DetourDlssSetOptions);
   }
   else if (feature == sl::kFeatureDLSS_G && std::strcmp(name, "slDLSSGSetOptions") == 0 && function != reinterpret_cast<void*>(&DetourDlssGSetOptions))
   {
      real_dlssg_set_options = reinterpret_cast<PFun_slDLSSGSetOptions*>(function);
      function = reinterpret_cast<void*>(&DetourDlssGSetOptions);
   }
   return result;
}
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive() || !Utils::Strings::EqualsIgnoreCase(name, L"sl.interposer.dll"))
      return;
   if (hooked.exchange(true, std::memory_order_acq_rel))
      return;

   ModuleHooks hooks(base);
   hooks.Add("slInit", &DetourInit, original_init);
   hooks.Add("slShutdown", &DetourShutdown, original_shutdown);
   hooks.Add("slSetD3DDevice", &DetourSetDevice, original_set_device);
   hooks.Add("slSetTag", &DetourSetTag, original_set_tag);
   hooks.Add("slSetTagForFrame", &DetourSetTagForFrame, original_set_tag_for_frame);
   hooks.Add("slGetFeatureFunction", &DetourGetFeatureFunction, original_get_feature_function);
   if (const size_t declared = hooks.Declare())
   {
      MarkStreamlineHooked();
      Log::Info("Compatibility: declared {} Streamline exports in sl.interposer.dll", declared);
   }
}

} // namespace Streamline
} // namespace Compatibility
} // namespace Luma
