#include "Validation/D3D12/D3D12Validation.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <iterator>
#include <string>

#include <d3d12sdklayers.h>
#include <wrl/client.h>

#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/Modules.hpp"
#include "Utils/Strings.hpp"
#include "Log/Log.hpp"
#include "Validation/Validation.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Validation {
namespace D3D12 {
namespace {

std::atomic<bool> device_created = false;
InfoQueueStore<ID3D12Device, ID3D12InfoQueue> store;
// Errors logged as they happen, with their stack: the first ones of each kind explain the rest, and one noisy kind doesn't use up the others'
constexpr uint32_t MAX_LIVE_ERRORS = 256;
constexpr uint8_t MAX_LIVE_ERRORS_PER_ID = 3;
// D3D12_MESSAGE_ID values in use stay under this; others share the last count
constexpr size_t TRACKED_IDS = 4096;
std::array<std::atomic<uint8_t>, TRACKED_IDS> live_per_id = {};

// "module+offset" of each frame above the debug layer's callback, the culprit's call among them
std::string DescribeStack()
{
   void* frames[40] = {};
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
   std::atomic<uint8_t>& per_id = live_per_id[std::min(size_t(id), TRACKED_IDS - 1)];
   if (per_id.load(std::memory_order_relaxed) >= MAX_LIVE_ERRORS_PER_ID || per_id.fetch_add(1, std::memory_order_relaxed) >= MAX_LIVE_ERRORS_PER_ID)
      return;
   static std::atomic<uint32_t> logged = 0;
   if (logged.fetch_add(1, std::memory_order_relaxed) >= MAX_LIVE_ERRORS)
      return;
   Log::Error("D3D12 validation live [#{}] on thread {}: {}\n   from {}", int(id), GetCurrentThreadId(), description ? description : "", DescribeStack());
}

std::atomic<bool> dred_on = false;

// Before the device is created: what the GPU was running, kept for when it's lost (ReportDeviceRemoved)
void EnableDred(PFN_D3D12_GET_DEBUG_INTERFACE get_debug_interface)
{
   ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings;
   if (!get_debug_interface || FAILED(get_debug_interface(IID_PPV_ARGS(&settings))))
   {
      Log::Warning("D3D12: DRED isn't available");
      return;
   }
   settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
   settings->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
   settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
   dred_on = true;
   Log::Info("D3D12: DRED turned on (breadcrumbs, with the game's compute shaders, and page faults are logged if the device is lost)");
}

std::string GetOperationName(D3D12_AUTO_BREADCRUMB_OP operation)
{
   static constexpr std::array<std::string_view, 47> NAMES = {"SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced",
      "ExecuteIndirect", "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource",
      "ClearRenderTargetView", "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present",
      "ResolveQueryData", "BeginSubmission", "EndSubmission", "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUint", "AtomicCopyBufferUint64",
      "ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2", "ProcessFrames1",
      "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo", "CopyRaytracingAccelerationStructure",
      "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion", "ResolveMotionVectorHeap", "SetPipelineState1",
      "InitializeExtensionCommand", "ExecuteExtensionCommand", "DispatchMesh", "EncodeFrame", "ResolveEncoderOutputMetadata", "Barrier", "BeginCommandList"};
   return size_t(operation) < NAMES.size() ? std::string(NAMES[size_t(operation)]) : std::format("op {}", uint32_t(operation));
}

std::string Name(const wchar_t* name)
{
   return name ? Utils::Strings::ToUtf8(std::wstring_view(name)) : std::string("unnamed");
}

void LogBreadcrumbs(ID3D12DeviceRemovedExtendedData1* dred)
{
   D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 output = {};
   if (FAILED(dred->GetAutoBreadcrumbsOutput1(&output)))
      return;
   uint32_t unfinished = 0;
   for (const D3D12_AUTO_BREADCRUMB_NODE1* node = output.pHeadAutoBreadcrumbNode; node; node = node->pNext)
   {
      const UINT32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
      // Lists the GPU finished, or never started, say nothing about where it stopped
      if (done >= node->BreadcrumbCount || !node->pCommandHistory)
         continue;
      unfinished++;
      const UINT32 first = done > 3 ? done - 3 : 0;
      const UINT32 last = std::min<UINT32>(node->BreadcrumbCount, done + 4);
      std::string operations;
      for (UINT32 i = first; i < last; i++)
      {
         operations += std::format("{}{}{}", i > first ? ", " : "", i == done ? ">" : "", GetOperationName(node->pCommandHistory[i]));
         for (UINT32 c = 0; c < node->BreadcrumbContextsCount; c++)
            if (node->pBreadcrumbContexts[c].BreadcrumbIndex == i && node->pBreadcrumbContexts[c].pContextString)
               operations += std::format(" \"{}\"", Name(node->pBreadcrumbContexts[c].pContextString));
      }
      Log::Error("D3D12 DRED: queue {} ({}), command list {} ({}): {} of {} operations done; around the first not done (>): {}",
         static_cast<const void*>(node->pCommandQueue), node->pCommandQueueDebugNameW ? Name(node->pCommandQueueDebugNameW) : Name(nullptr),
         static_cast<const void*>(node->pCommandList), node->pCommandListDebugNameW ? Name(node->pCommandListDebugNameW) : Name(nullptr), done,
         node->BreadcrumbCount, operations);
   }
   if (!unfinished)
      Log::Error("D3D12 DRED: every recorded command list finished");
}

void LogPageFault(ID3D12DeviceRemovedExtendedData1* dred)
{
   D3D12_DRED_PAGE_FAULT_OUTPUT1 output = {};
   if (FAILED(dred->GetPageFaultAllocationOutput1(&output)) || !output.PageFaultVA)
   {
      Log::Error("D3D12 DRED: no page fault");
      return;
   }
   Log::Error("D3D12 DRED: page fault at 0x{:X}", output.PageFaultVA);
   const auto list = [](const char* what, const D3D12_DRED_ALLOCATION_NODE1* node) {
      for (uint32_t count = 0; node && count < 16; node = node->pNext, count++)
         Log::Error("D3D12 DRED:   {} {} ({}, type {})", what, static_cast<const void*>(node->pObject), Name(node->ObjectNameW), int(node->AllocationType));
   };
   list("existing", output.pHeadExistingAllocationNode);
   list("recently freed", output.pHeadRecentFreedAllocationNode);
}
} // namespace

bool IsDredOn()
{
   return dred_on.load(std::memory_order_relaxed);
}

void MarkDispatch(ID3D12GraphicsCommandList* command_list, uint32_t compute_hash, bool replaced)
{
   wchar_t text[32] = {};
   const auto written = std::format_to_n(text, std::size(text) - 1, L"cs 0x{:08X}{}", compute_hash, replaced ? L" luma" : L"");
   Hooks::Scope::Guard scope;
   // Metadata 0: a UTF-16 string, which DRED keeps as the breadcrumb's context
   command_list->SetMarker(0, text, UINT((written.out - text + 1) * sizeof(wchar_t)));
}

void NameSubmitted(UINT count, ID3D12CommandList* const* command_lists, const void* caller)
{
   if (!dred_on.load(std::memory_order_relaxed) || !command_lists)
      return;
   Hooks::Scope::Guard scope;
   std::wstring name;
   for (UINT i = 0; i < count; i++)
   {
      ID3D12CommandList* command_list = command_lists[i];
      UINT size = 0;
      if (!command_list || (SUCCEEDED(command_list->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, nullptr)) && size))
         continue;
      if (name.empty())
      {
         HMODULE module = nullptr;
         GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(caller), &module);
         name = L"submitted by " + (module ? System::Modules::GetPath(module).filename().wstring() : std::wstring(L"?"));
      }
      command_list->SetName(name.c_str());
   }
}

void ReportDeviceRemoved(ID3D12Device* device)
{
   static std::atomic<bool> reported = false;
   if (!device || reported.exchange(true))
      return;
   Hooks::Scope::Guard scope;
   const HRESULT reason = device->GetDeviceRemovedReason();
   Log::Error("D3D12: device {} was lost (0x{:08X})", static_cast<void*>(device), uint32_t(reason));
   ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred))))
   {
      Log::Error("D3D12: no DRED for it (Development > Validation > Device Removed Data records it from the next start)");
      return;
   }
   LogBreadcrumbs(dred.Get());
   LogPageFault(dred.Get());
}

void EnableDebugLayer()
{
   if (device_created.exchange(true))
      return;
   const bool gpu_validation = WantsGpuValidation();
   const bool debug_layer = WantsDebugLayer() || gpu_validation;
   SetActiveLayers(false, false);
   // Inside the game's D3D12CreateDevice, so d3d12.dll is loaded
   const auto get_debug_interface =
      reinterpret_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(System::Modules::FindExport(System::Modules::FindSystemModule(L"d3d12.dll"), "D3D12GetDebugInterface"));
   if (WantsDred())
      EnableDred(get_debug_interface);
   if (!debug_layer)
      return;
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
   SetActiveLayers(true, gpu_validated);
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
