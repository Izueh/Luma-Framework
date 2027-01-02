#include "System/DXGI/DXGIMemory.hpp"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Hooks/HookScope.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace System {
namespace DXGI {
namespace {

constexpr uint64_t BYTES_PER_MB = 1024ull * 1024ull;

uint64_t PackLuid(const LUID& luid)
{
   return (uint64_t(uint32_t(luid.HighPart)) << 32) | uint64_t(luid.LowPart);
}
} // namespace

std::optional<VideoMemoryInfo> QueryVideoMemory(uint64_t adapter_luid)
{
   Hooks::Scope::Guard scope;
   ComPtr<IDXGIFactory4> factory;
   if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory)
      return std::nullopt;

   ComPtr<IDXGIAdapter1> chosen;
   DXGI_ADAPTER_DESC1 chosen_desc = {};
   for (UINT i = 0;; i++)
   {
      ComPtr<IDXGIAdapter1> adapter;
      if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
         break;
      DXGI_ADAPTER_DESC1 desc = {};
      if (FAILED(adapter->GetDesc1(&desc)))
         continue;
      if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
         continue;
      if (adapter_luid != 0)
      {
         if (PackLuid(desc.AdapterLuid) == adapter_luid)
         {
            chosen = std::move(adapter);
            chosen_desc = desc;
            break;
         }
      }
      else if (!chosen || desc.DedicatedVideoMemory > chosen_desc.DedicatedVideoMemory)
      {
         chosen = std::move(adapter);
         chosen_desc = desc;
      }
   }
   if (!chosen)
      return std::nullopt;

   VideoMemoryInfo info = {};
   info.dedicated_mb = chosen_desc.DedicatedVideoMemory / BYTES_PER_MB;
   info.budget_mb = info.dedicated_mb;

   ComPtr<IDXGIAdapter3> adapter3;
   if (SUCCEEDED(chosen.As(&adapter3)) && adapter3)
   {
      DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
      if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
      {
         if (memory.Budget > 0)
            info.budget_mb = memory.Budget / BYTES_PER_MB;
         info.current_usage_mb = memory.CurrentUsage / BYTES_PER_MB;
      }
   }
   return info;
}
} // namespace DXGI
} // namespace System
} // namespace Luma
