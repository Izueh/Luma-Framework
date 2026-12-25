#pragma once

#include <cstdint>
#include <d3d12.h>

namespace Luma {
namespace Display {
namespace D3D12 {

// A previous timeout may leave a stale event signal. Only the fence proves completion.
inline HRESULT WaitForFence(ID3D12Fence* fence, UINT64 value, HANDLE event = nullptr)
{
   if (!value)
      return S_OK;
   if (!fence)
      return E_INVALIDARG;
   const ULONGLONG deadline = GetTickCount64() + 2000;
   for (;;)
   {
      const UINT64 completed = fence->GetCompletedValue();
      if (completed == UINT64_MAX)
         return DXGI_ERROR_DEVICE_REMOVED;
      if (completed >= value)
         return S_OK;
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline)
         return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
      if (!event)
      {
         Sleep(1);
         continue;
      }
      if (const HRESULT hr = fence->SetEventOnCompletion(value, event); FAILED(hr))
         return hr;
      if (WaitForSingleObject(event, DWORD(deadline - now)) == WAIT_FAILED)
         return HRESULT_FROM_WIN32(GetLastError());
   }
}
} // namespace D3D12
} // namespace Display
} // namespace Luma
