#include "Validation/D3D12/D3D12Validation.hpp"

#include <atomic>
#include <format>
#include <iterator>
#include <string>

#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include "Settings/SettingKeys.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/Modules.hpp"
#include "Log/Log.hpp"
#include "Validation/Validation.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Validation {
namespace D3D12 {
namespace {
std::atomic<bool> device_created = false;
InfoQueueStore<ID3D12Device, ID3D12InfoQueue> store;
// Errors logged as they happen, with their stack: the first ones explain the rest
constexpr uint32_t MAX_LIVE_ERRORS = 32;

// "module+offset" of each frame above the debug layer's callback, the culprit's call among them
std::string DescribeStack()
{
   void* frames[24] = {};
   const USHORT count = CaptureStackBackTrace(2, USHORT(std::size(frames)), frames, nullptr);
   std::string text;
   for (USHORT i = 0; i < count; i++)
   {
      HMODULE module = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(frames[i]),
         &module);
      const std::string name = module ? System::Modules::GetPath(module).filename().string() : std::string("?");
      text += std::format("{}{}+0x{:X}", i ? " <- " : "", name, uintptr_t(frames[i]) - uintptr_t(module));
   }
   return text;
}

// Errors as they happen, on the thread that made the call: the queue's own read only comes at the next present, without who called
void CALLBACK OnMessage(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR description, void*)
{
   if (severity > D3D12_MESSAGE_SEVERITY_ERROR)
      return;
   static std::atomic<uint32_t> logged = 0;
   if (logged.fetch_add(1, std::memory_order_relaxed) >= MAX_LIVE_ERRORS)
      return;
   Log::Error("D3D12 validation live [#{}] on thread {}: {}\n   from {}", int(id), GetCurrentThreadId(), description ? description : "", DescribeStack());
}
} // namespace

void EnableDebugLayer()
{
   if (device_created.exchange(true))
      return;
   const bool gpu_validation = WantsGpuValidation();
   // GPU-based validation is part of the debug layer
   const bool debug_layer = WantsDebugLayer() || gpu_validation;
   SetActiveLayers({.debug_layer = false, .gpu_validation = false});
   if (!debug_layer)
      return;
   // Inside the game's D3D12CreateDevice, so d3d12.dll is loaded
   const auto get_debug_interface =
      reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(System::Modules::FindExport(System::Modules::FindSystemModule(L"d3d12.dll"), "D3D12GetDebugInterface"));
   ComPtr<ID3D12Debug> debug;
   if (!get_debug_interface || FAILED(get_debug_interface(IID_PPV_ARGS(&debug))))
   {
      Log::Warning("D3D12: the debug layer isn't available (Windows' \"Graphics Tools\" optional feature isn't installed?)");
      return;
   }
   debug->EnableDebugLayer();
   bool gpu_validated = false;
   if (gpu_validation)
   {
      if (ComPtr<ID3D12Debug1> debug1; SUCCEEDED(debug.As(&debug1)))
      {
         debug1->SetEnableGPUBasedValidation(TRUE);
         gpu_validated = true;
      }
      else
         Log::Warning("D3D12: GPU-based validation isn't available");
   }
   SetActiveLayers({.debug_layer = true, .gpu_validation = gpu_validated});
   Log::Info("D3D12: debug layer turned on{}", gpu_validated ? ", with GPU-based validation" : "");
}

void WatchDeviceMessages(ID3D12Device* device)
{
   device_created = true;
   if (!WatchInfoQueue<Api::D3D12>(store, device))
      return;
   // The callback goes with the device's info queue
   ComPtr<ID3D12InfoQueue1> info_queue1;
   DWORD cookie = 0;
   if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&info_queue1))))
      info_queue1->RegisterMessageCallback(&OnMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
}

void ReadMessages()
{
   ReadInfoQueues<Api::D3D12, D3D12_MESSAGE>(store);
}

void StopWatchingDevice(ID3D12Device* device)
{
   StopWatchingInfoQueue<Api::D3D12, D3D12_MESSAGE>(store, device);
}
} // namespace D3D12
} // namespace Validation
} // namespace Luma
