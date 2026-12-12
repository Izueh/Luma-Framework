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
namespace XeSS {
namespace {
// Init flags from xess.h.
constexpr uint32_t XESS_FLAG_LDR_INPUT_COLOR = 1u << 6;
constexpr uint32_t XESS_FLAG_ENABLE_AUTOEXPOSURE = 1u << 8;

uint32_t ApplyXeSSInitFlags(uint32_t flags, const SrOptions& opts)
{
   if (opts.force_hdr.has_value())
   {
      if (*opts.force_hdr)
         flags &= ~XESS_FLAG_LDR_INPUT_COLOR;
      else
         flags |= XESS_FLAG_LDR_INPUT_COLOR;
   }
   if (opts.force_auto_exposure.has_value())
   {
      if (*opts.force_auto_exposure)
         flags |= XESS_FLAG_ENABLE_AUTOEXPOSURE;
      else
         flags &= ~XESS_FLAG_ENABLE_AUTOEXPOSURE;
   }
   return flags;
}

using XeSSResult = int32_t;

#pragma pack(push, 8)

struct XeSS2D
{
   uint32_t x;
   uint32_t y;
};

struct XeSSD3D11InitParams
{
   XeSS2D output_resolution;
   int32_t quality_setting;
   uint32_t init_flags;
};

struct XeSSD3D12InitParams
{
   XeSS2D output_resolution;
   int32_t quality_setting;
   uint32_t init_flags;
   uint32_t creation_node_mask;
   uint32_t visible_node_mask;
   void* temp_buffer_heap;
   uint64_t buffer_heap_offset;
   void* temp_texture_heap;
   uint64_t texture_heap_offset;
   void* pipeline_library;
};

struct XeSSD3D11ExecuteParams
{
   void* color;
   void* velocity;
   void* depth;
   void* exposure_scale_texture;
   void* responsive_pixel_mask;
   void* output;
   float jitter_x;
   float jitter_y;
   float exposure_scale;
   uint32_t reset_history;
   uint32_t input_width;
   uint32_t input_height;
   XeSS2D input_color_base;
   XeSS2D input_mv_base;
   XeSS2D input_depth_base;
   XeSS2D input_responsive_base;
   XeSS2D reserved0;
   XeSS2D output_color_base;
};

struct XeSSD3D12ExecuteParams
{
   void* color;
   void* velocity;
   void* depth;
   void* exposure_scale_texture;
   void* responsive_pixel_mask;
   void* output;
   float jitter_x;
   float jitter_y;
   float exposure_scale;
   uint32_t reset_history;
   uint32_t input_width;
   uint32_t input_height;
   XeSS2D input_color_base;
   XeSS2D input_mv_base;
   XeSS2D input_depth_base;
   XeSS2D input_responsive_base;
   XeSS2D reserved0;
   XeSS2D output_color_base;
   void* descriptor_heap;
   uint32_t descriptor_heap_offset;
};

struct XeFgResourceData
{
   uint32_t type;
   uint32_t validity;
   XeSS2D resource_base;
   XeSS2D resource_size;
   void* resource;
   uint32_t incoming_state;
};

#pragma pack(pop)

using XeSSD3D11InitFn = XeSSResult(__cdecl*)(void* ctx, const XeSSD3D11InitParams* params);
using XeSSD3D11ExecuteFn = XeSSResult(__cdecl*)(void* ctx, const XeSSD3D11ExecuteParams* params);
using XeSSD3D12InitFn = XeSSResult(__cdecl*)(void* ctx, const XeSSD3D12InitParams* params);
using XeSSD3D12ExecuteFn = XeSSResult(__cdecl*)(void* ctx, void* cmd_list, const XeSSD3D12ExecuteParams* params);
using XeFgSetEnabledFn = XeSSResult(__cdecl*)(void* handle, uint32_t enable);
using XeFgTagResourceFn = XeSSResult(__cdecl*)(void* handle, void* cmd_list, uint32_t frame_id, const XeFgResourceData* data);

XeSSD3D11InitFn original_d3d11_init = nullptr;
XeSSD3D11ExecuteFn original_d3d11_execute = nullptr;
XeSSD3D12InitFn original_d3d12_init = nullptr;
XeSSD3D12ExecuteFn original_d3d12_execute = nullptr;
XeFgSetEnabledFn original_fg_set_enabled = nullptr;
XeFgTagResourceFn original_fg_tag_resource = nullptr;

std::atomic<bool> d3d11_hooked = false;
std::atomic<bool> d3d12_hooked = false;
std::atomic<bool> fg_hooked = false;
std::atomic<bool> logged_hdr_override = false;

template <bool IsD3D12, typename ExecParams>
uint64_t SwapMirrorsInExec(ExecParams& params)
{
   uint64_t swapped = 0;
   auto swap = [&](void*& slot) {
      if (!slot)
         return;
      void* mirror = IsD3D12 ? D3D12::FindMirrorResource(slot) : D3D11::FindMirrorResource(slot);
      if (mirror && mirror != slot)
      {
         slot = mirror;
         ++swapped;
      }
   };
   swap(params.color);
   swap(params.velocity);
   swap(params.depth);
   swap(params.exposure_scale_texture);
   swap(params.responsive_pixel_mask);
   swap(params.output);
   return swapped;
}

XeSSResult __cdecl DetourD3D11Init(void* ctx, const XeSSD3D11InitParams* params)
{
   if (Hooks::Scope::IsActive() || !params)
      return original_d3d11_init(ctx, params);

   XeSSD3D11InitParams copy = *params;
   {
      Hooks::Scope::Guard scope;
      SrOptions effective;
      effective.force_hdr = GetForceHdr();
      effective.force_auto_exposure = GetForceAutoExposure();
      const uint32_t updated = ApplyXeSSInitFlags(copy.init_flags, effective);
      if (updated != copy.init_flags)
      {
         if (effective.force_hdr.has_value())
         {
            RecordHdrOverride();
            if (!logged_hdr_override.exchange(true, std::memory_order_relaxed))
               Log::Info("Compatibility XeSS: overrode init flags 0x{:X} -> 0x{:X} (force_hdr={})", copy.init_flags, updated, *effective.force_hdr);
         }
         copy.init_flags = updated;
      }
   }
   return original_d3d11_init(ctx, &copy);
}

XeSSResult __cdecl DetourD3D11Execute(void* ctx, const XeSSD3D11ExecuteParams* params)
{
   if (Hooks::Scope::IsActive() || !params)
      return original_d3d11_execute(ctx, params);

   RecordSrCall();
   XeSSD3D11ExecuteParams copy = *params;
   {
      Hooks::Scope::Guard scope;
      if (ShouldMirrorResources())
      {
         if (const uint64_t count = SwapMirrorsInExec<false>(copy); count > 0)
            RecordMirroredResource(count);
      }
      if (const std::optional<float> pre_exp = GetForcePreExposure())
         copy.exposure_scale = *pre_exp;
   }
   return original_d3d11_execute(ctx, &copy);
}

XeSSResult __cdecl DetourD3D12Init(void* ctx, const XeSSD3D12InitParams* params)
{
   if (Hooks::Scope::IsActive() || !params)
      return original_d3d12_init(ctx, params);

   XeSSD3D12InitParams copy = *params;
   {
      Hooks::Scope::Guard scope;
      SrOptions effective;
      effective.force_hdr = GetForceHdr();
      effective.force_auto_exposure = GetForceAutoExposure();
      const uint32_t updated = ApplyXeSSInitFlags(copy.init_flags, effective);
      if (updated != copy.init_flags)
      {
         if (effective.force_hdr.has_value())
         {
            RecordHdrOverride();
            if (!logged_hdr_override.exchange(true, std::memory_order_relaxed))
               Log::Info("Compatibility XeSS: overrode init flags 0x{:X} -> 0x{:X} (force_hdr={})", copy.init_flags, updated, *effective.force_hdr);
         }
         copy.init_flags = updated;
      }
   }
   return original_d3d12_init(ctx, &copy);
}

XeSSResult __cdecl DetourD3D12Execute(void* ctx, void* cmd_list, const XeSSD3D12ExecuteParams* params)
{
   if (Hooks::Scope::IsActive() || !params)
      return original_d3d12_execute(ctx, cmd_list, params);

   RecordSrCall();
   XeSSD3D12ExecuteParams copy = *params;
   {
      Hooks::Scope::Guard scope;
      if (ShouldMirrorResources())
      {
         if (const uint64_t count = SwapMirrorsInExec<true>(copy); count > 0)
            RecordMirroredResource(count);
      }
      if (const std::optional<float> pre_exp = GetForcePreExposure())
         copy.exposure_scale = *pre_exp;
   }
   return original_d3d12_execute(ctx, cmd_list, &copy);
}

XeSSResult __cdecl DetourFgSetEnabled(void* handle, uint32_t enable)
{
   if (!Hooks::Scope::IsActive())
   {
      RecordFgCall();
      if (enable != 0)
         RecordNativeFgActive("XeSS-FG");
   }
   return original_fg_set_enabled(handle, enable);
}

XeSSResult __cdecl DetourFgTagResource(void* handle, void* cmd_list, uint32_t frame_id, const XeFgResourceData* data)
{
   if (Hooks::Scope::IsActive() || !data)
      return original_fg_tag_resource(handle, cmd_list, frame_id, data);

   RecordFgCall();
   XeFgResourceData copy = *data;
   {
      Hooks::Scope::Guard scope;
      if (ShouldMirrorResources() && copy.resource)
      {
         if (void* mirror = D3D12::FindMirrorResource(copy.resource); mirror && mirror != copy.resource)
         {
            copy.resource = mirror;
            RecordMirroredResource(1);
         }
      }
   }
   return original_fg_tag_resource(handle, cmd_list, frame_id, &copy);
}
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive())
      return;
   HMODULE module = static_cast<HMODULE>(base);

   if (Utils::Strings::EqualsIgnoreCase(name, L"libxess_dx11.dll") && !d3d11_hooked.exchange(true, std::memory_order_acq_rel))
   {
      std::vector<Hooks::Hook> hooks;
      if (void* addr = System::Modules::FindExport(module, "xessD3D11Init"))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{addr, "libxess_dx11.dll!xessD3D11Init"}, reinterpret_cast<void*>(&DetourD3D11Init),
            reinterpret_cast<void**>(&original_d3d11_init)});
      if (void* addr = System::Modules::FindExport(module, "xessD3D11Execute"))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{addr, "libxess_dx11.dll!xessD3D11Execute"}, reinterpret_cast<void*>(&DetourD3D11Execute),
            reinterpret_cast<void**>(&original_d3d11_execute)});
      if (!hooks.empty())
      {
         Hooks::Declare(hooks);
         MarkXeSSHooked();
         Log::Info("Compatibility: hooked {} XeSS D3D11 exports in libxess_dx11.dll", hooks.size());
      }
   }
   else if (Utils::Strings::EqualsIgnoreCase(name, L"libxess.dll") && !d3d12_hooked.exchange(true, std::memory_order_acq_rel))
   {
      std::vector<Hooks::Hook> hooks;
      if (void* addr = System::Modules::FindExport(module, "xessD3D12Init"))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{addr, "libxess.dll!xessD3D12Init"}, reinterpret_cast<void*>(&DetourD3D12Init),
            reinterpret_cast<void**>(&original_d3d12_init)});
      if (void* addr = System::Modules::FindExport(module, "xessD3D12Execute"))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{addr, "libxess.dll!xessD3D12Execute"}, reinterpret_cast<void*>(&DetourD3D12Execute),
            reinterpret_cast<void**>(&original_d3d12_execute)});
      if (!hooks.empty())
      {
         Hooks::Declare(hooks);
         MarkXeSSHooked();
         Log::Info("Compatibility: hooked {} XeSS D3D12 exports in libxess.dll", hooks.size());
      }
   }
   else if (Utils::Strings::EqualsIgnoreCase(name, L"libxess_fg.dll") && !fg_hooked.exchange(true, std::memory_order_acq_rel))
   {
      std::vector<Hooks::Hook> hooks;
      if (void* addr = System::Modules::FindExport(module, "xefgSwapChainSetEnabled"))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{addr, "libxess_fg.dll!xefgSwapChainSetEnabled"},
            reinterpret_cast<void*>(&DetourFgSetEnabled), reinterpret_cast<void**>(&original_fg_set_enabled)});
      if (void* addr = System::Modules::FindExport(module, "xefgSwapChainD3D12TagFrameResource"))
         hooks.push_back(Hooks::Hook{Hooks::AddressTarget{addr, "libxess_fg.dll!xefgSwapChainD3D12TagFrameResource"},
            reinterpret_cast<void*>(&DetourFgTagResource), reinterpret_cast<void**>(&original_fg_tag_resource)});
      if (!hooks.empty())
      {
         Hooks::Declare(hooks);
         MarkXeSSFgHooked();
         Log::Info("Compatibility: hooked {} XeSS-FG exports in libxess_fg.dll", hooks.size());
      }
   }
}
} // namespace XeSS
} // namespace Compatibility
} // namespace Luma
