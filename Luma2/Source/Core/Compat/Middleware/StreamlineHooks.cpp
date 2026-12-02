#include "Compat/Middleware/StreamlineHooks.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include <Windows.h>

#include "Compat/Middleware/D3D11/D3D11Middleware.hpp"
#include "Compat/Middleware/D3D12/D3D12Middleware.hpp"
#include "Compat/Middleware/Middleware.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compat {
namespace Middleware {
namespace Streamline {
namespace {
using SlResult = int;
using SlFeature = uint32_t;
constexpr SlFeature SL_FEATURE_DLSS = 0;
constexpr SlFeature SL_FEATURE_DLSS_G = 2;

enum class SlBoolean : char
{
   False = 0,
   True = 1,
   Invalid = 2,
};

struct SlStructType
{
   uint32_t data1;
   uint16_t data2;
   uint16_t data3;
   uint8_t data4[8];
};

struct SlBaseStructure
{
   SlBaseStructure* next;
   SlStructType struct_type;
   size_t struct_version;
};

struct SlExtent
{
   uint32_t top;
   uint32_t left;
   uint32_t width;
   uint32_t height;
};

struct SlResource : SlBaseStructure
{
   char type;
   void* native;
   void* memory;
   void* view;
   uint32_t state;
};

struct SlResourceTag : SlBaseStructure
{
   SlResource* resource;
   uint32_t type;
   uint32_t lifecycle;
   SlExtent extent;
};

struct SlDlssOptions : SlBaseStructure
{
   uint32_t mode;
   uint32_t output_width;
   uint32_t output_height;
   float sharpness;
   float pre_exposure;
   float exposure_scale;
   SlBoolean color_buffers_hdr;
   SlBoolean indicator_invert_axis_x;
   SlBoolean indicator_invert_axis_y;
   uint32_t dlaa_preset;
   uint32_t quality_preset;
   uint32_t balanced_preset;
   uint32_t performance_preset;
   uint32_t ultra_performance_preset;
   uint32_t ultra_quality_preset;
   SlBoolean use_auto_exposure;
   SlBoolean alpha_upscaling_enabled;
};

struct SlDlssGOptions : SlBaseStructure
{
   uint32_t mode;
   uint32_t num_frames_to_generate;
   uint32_t flags;
};

using SlSetTagFn = SlResult(__cdecl*)(const void* viewport, const SlResourceTag* tags, uint32_t num_tags, void* cmd_buffer);
using SlSetTagForFrameFn = SlResult(__cdecl*)(const void* frame, const void* viewport, const SlResourceTag* tags, uint32_t num_tags, void* cmd_buffer);
using SlGetFeatureFunctionFn = SlResult(__cdecl*)(SlFeature feature, const char* function_name, void*& function);
using SlDlssSetOptionsFn = SlResult(__cdecl*)(const void* viewport, const SlDlssOptions& options);
using SlDlssGSetOptionsFn = SlResult(__cdecl*)(const void* viewport, const SlDlssGOptions& options);

SlSetTagFn original_set_tag = nullptr;
SlSetTagForFrameFn original_set_tag_for_frame = nullptr;
SlGetFeatureFunctionFn original_get_feature_function = nullptr;
std::atomic<SlDlssSetOptionsFn> real_dlss_set_options = nullptr;
std::atomic<SlDlssGSetOptionsFn> real_dlssg_set_options = nullptr;

std::atomic<bool> hooked = false;
std::atomic<bool> game_hosted = false;
std::atomic<bool> logged_hdr_override = false;

struct SavedSlResource
{
   SlResource* resource = nullptr;
   void* original_native = nullptr;
};

void SwapMirrorsInTags(const SlResourceTag* tags, uint32_t num_tags, std::vector<SavedSlResource>& saved)
{
   if (!tags || num_tags == 0 || !ShouldMirrorResources())
      return;
   for (uint32_t i = 0; i < num_tags; ++i)
   {
      SlResource* res = tags[i].resource;
      if (!res || !res->native)
         continue;
      void* mirror = D3D12::TryFindMirrorFromUnknown(res->native);
      if (!mirror)
         mirror = D3D11::TryFindMirrorFromUnknown(res->native);
      if (mirror && mirror != res->native)
      {
         saved.push_back({res, res->native});
         res->native = mirror;
      }
   }
   if (!saved.empty())
      RecordMirroredResource(saved.size());
}

void RestoreTags(const std::vector<SavedSlResource>& saved)
{
   for (const SavedSlResource& entry : saved)
      entry.resource->native = entry.original_native;
}

SlResult __cdecl DetourSetTag(const void* viewport, const SlResourceTag* tags, uint32_t num_tags, void* cmd_buffer)
{
   if (Hooks::Scope::IsActive())
      return original_set_tag(viewport, tags, num_tags, cmd_buffer);

   std::vector<SavedSlResource> saved;
   {
      Hooks::Scope::Guard scope;
      SwapMirrorsInTags(tags, num_tags, saved);
   }
   const SlResult result = original_set_tag(viewport, tags, num_tags, cmd_buffer);
   RestoreTags(saved);
   return result;
}

SlResult __cdecl DetourSetTagForFrame(const void* frame, const void* viewport, const SlResourceTag* tags, uint32_t num_tags, void* cmd_buffer)
{
   if (Hooks::Scope::IsActive())
      return original_set_tag_for_frame(frame, viewport, tags, num_tags, cmd_buffer);

   std::vector<SavedSlResource> saved;
   {
      Hooks::Scope::Guard scope;
      SwapMirrorsInTags(tags, num_tags, saved);
   }
   const SlResult result = original_set_tag_for_frame(frame, viewport, tags, num_tags, cmd_buffer);
   RestoreTags(saved);
   return result;
}

SlResult __cdecl DetourDlssSetOptions(const void* viewport, const SlDlssOptions& options)
{
   SlDlssSetOptionsFn real_fn = real_dlss_set_options.load(std::memory_order_acquire);
   if (!real_fn)
      return 0;
   if (Hooks::Scope::IsActive())
      return real_fn(viewport, options);

   RecordSrCall();
   auto& mutable_opts = const_cast<SlDlssOptions&>(options);
   const SlBoolean orig_hdr = mutable_opts.color_buffers_hdr;
   const float orig_pre_exp = mutable_opts.pre_exposure;
   const SlBoolean orig_auto_exp = mutable_opts.use_auto_exposure;
   const uint32_t orig_presets[6] = {
      mutable_opts.dlaa_preset,
      mutable_opts.quality_preset,
      mutable_opts.balanced_preset,
      mutable_opts.performance_preset,
      mutable_opts.ultra_performance_preset,
      mutable_opts.ultra_quality_preset,
   };

   bool modified = false;
   if (const std::optional<bool> force_hdr = GetForceHdr())
   {
      const SlBoolean target = *force_hdr ? SlBoolean::True : SlBoolean::False;
      if (mutable_opts.color_buffers_hdr != target)
      {
         mutable_opts.color_buffers_hdr = target;
         modified = true;
         RecordHdrOverride();
         if (!logged_hdr_override.exchange(true, std::memory_order_relaxed))
            Log::Info("Middleware Streamline: overrode DLSSOptions::colorBuffersHDR -> {}", *force_hdr);
      }
   }
   if (const std::optional<float> pre_exp = GetForcePreExposure())
   {
      mutable_opts.pre_exposure = *pre_exp;
      modified = true;
   }
   if (options.struct_version >= 2)
   {
      if (const std::optional<bool> auto_exp = GetForceAutoExposure())
      {
         mutable_opts.use_auto_exposure = *auto_exp ? SlBoolean::True : SlBoolean::False;
         modified = true;
      }
   }
   if (const std::optional<uint32_t> preset = GetForceRenderPreset())
   {
      mutable_opts.dlaa_preset = *preset;
      mutable_opts.quality_preset = *preset;
      mutable_opts.balanced_preset = *preset;
      mutable_opts.performance_preset = *preset;
      mutable_opts.ultra_performance_preset = *preset;
      mutable_opts.ultra_quality_preset = *preset;
      modified = true;
   }

   const SlResult result = real_fn(viewport, options);
   if (modified)
   {
      mutable_opts.color_buffers_hdr = orig_hdr;
      mutable_opts.pre_exposure = orig_pre_exp;
      if (options.struct_version >= 2)
         mutable_opts.use_auto_exposure = orig_auto_exp;
      mutable_opts.dlaa_preset = orig_presets[0];
      mutable_opts.quality_preset = orig_presets[1];
      mutable_opts.balanced_preset = orig_presets[2];
      mutable_opts.performance_preset = orig_presets[3];
      mutable_opts.ultra_performance_preset = orig_presets[4];
      mutable_opts.ultra_quality_preset = orig_presets[5];
   }
   return result;
}

SlResult __cdecl DetourDlssGSetOptions(const void* viewport, const SlDlssGOptions& options)
{
   SlDlssGSetOptionsFn real_fn = real_dlssg_set_options.load(std::memory_order_acquire);
   if (!real_fn)
      return 0;
   if (!Hooks::Scope::IsActive())
   {
      RecordFgCall();
      if (options.mode != 0)
         RecordNativeFgActive("DLSS-G (Streamline)");
   }
   return real_fn(viewport, options);
}

SlResult __cdecl DetourGetFeatureFunction(SlFeature feature, const char* function_name, void*& function)
{
   const SlResult result = original_get_feature_function(feature, function_name, function);
   if (Hooks::Scope::IsActive() || result != 0 || !function || !function_name)
      return result;

   if (feature == SL_FEATURE_DLSS && std::strcmp(function_name, "slDLSSSetOptions") == 0)
   {
      real_dlss_set_options.store(reinterpret_cast<SlDlssSetOptionsFn>(function), std::memory_order_release);
      function = reinterpret_cast<void*>(&DetourDlssSetOptions);
   }
   else if (feature == SL_FEATURE_DLSS_G && std::strcmp(function_name, "slDLSSGSetOptions") == 0)
   {
      real_dlssg_set_options.store(reinterpret_cast<SlDlssGSetOptionsFn>(function), std::memory_order_release);
      function = reinterpret_cast<void*>(&DetourDlssGSetOptions);
   }
   return result;
}
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive() || !Utils::Strings::EqualsIgnoreCase(name, L"sl.interposer.dll"))
      return;
   game_hosted.store(true, std::memory_order_release);
   if (hooked.exchange(true, std::memory_order_acq_rel))
      return;

   HMODULE module = static_cast<HMODULE>(base);
   std::vector<Hooks::Hook> hooks;
   auto add = [&](const char* export_name, const char* label, void* detour, void** original) {
      if (void* address = System::Modules::FindExport(module, export_name))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{address, label}, detour, original});
   };

   add("slSetTag", "sl.interposer.dll!slSetTag", reinterpret_cast<void*>(&DetourSetTag), reinterpret_cast<void**>(&original_set_tag));
   add("slSetTagForFrame", "sl.interposer.dll!slSetTagForFrame", reinterpret_cast<void*>(&DetourSetTagForFrame),
      reinterpret_cast<void**>(&original_set_tag_for_frame));
   add("slGetFeatureFunction", "sl.interposer.dll!slGetFeatureFunction", reinterpret_cast<void*>(&DetourGetFeatureFunction),
      reinterpret_cast<void**>(&original_get_feature_function));

   if (!hooks.empty())
   {
      Hooks::Declare(hooks);
      MarkStreamlineHooked();
      Log::Info("Middleware: hooked {} Streamline exports in sl.interposer.dll", hooks.size());
   }
}

bool IsGameHosted()
{
   return game_hosted.load(std::memory_order_acquire);
}
} // namespace Streamline
} // namespace Middleware
} // namespace Compat
} // namespace Luma
