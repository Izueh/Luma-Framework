#include "Profile/D3D11GpuTime.hpp"
#include "Profile/D3D12GpuTime.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <dxgi1_4.h>
#include <thread>
#include <wrl/client.h>

namespace {

// Types
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

struct TestQueue
{
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list; // Copies for a few milliseconds
   ComPtr<ID3D12Resource> source, target;
};

// Constants
constexpr UINT64 BUFFER_SIZE = 16 * 1024 * 1024;
constexpr auto IDLE_TIME = std::chrono::milliseconds(40);

// State
UINT executed_lists = 0;

// Helpers
void STDMETHODCALLTYPE ExecuteNative(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
   executed_lists = count;
   queue->ExecuteCommandLists(count, lists);
}

bool Create(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type, UINT copies, TestQueue& out)
{
   const D3D12_COMMAND_QUEUE_DESC queue = {.Type = type};
   const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   const D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = BUFFER_SIZE, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {.Count = 1}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   if (FAILED(device->CreateCommandQueue(&queue, IID_PPV_ARGS(&out.queue))) || FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&out.allocator))) ||
      FAILED(device->CreateCommandList(0, type, out.allocator.Get(), nullptr, IID_PPV_ARGS(&out.list))) ||
      FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out.source))) ||
      FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out.target))))
      return false;
   for (UINT i = 0; i < copies; ++i)
      out.list->CopyBufferRegion(out.target.Get(), 0, out.source.Get(), 0, BUFFER_SIZE);
   return SUCCEEDED(out.list->Close());
}

void Wait(ID3D12Device* device, ID3D12CommandQueue* queue)
{
   ComPtr<ID3D12Fence> fence;
   if (SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) && SUCCEEDED(queue->Signal(fence.Get(), 1)))
      fence->SetEventOnCompletion(1, nullptr);
}

double GetSeconds(Clock::time_point start)
{
   return std::chrono::duration<double>(Clock::now() - start).count();
}

int TestD3D11()
{
   using namespace Luma::Profile::GpuTime;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context, deferred;
   ComPtr<ID3D11Buffer> source, target;
   ComPtr<ID3D11Texture2D> back_buffer;
   ComPtr<ID3D11Query> finished;
   const D3D11_BUFFER_DESC buffer = {.ByteWidth = UINT(BUFFER_SIZE)};
   const CD3D11_TEXTURE2D_DESC texture(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 1, D3D11_BIND_RENDER_TARGET);
   const D3D11_QUERY_DESC event = {.Query = D3D11_QUERY_EVENT};
   if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)) ||
      FAILED(device->CreateDeferredContext(0, &deferred)) || FAILED(device->CreateBuffer(&buffer, nullptr, &source)) || FAILED(device->CreateBuffer(&buffer, nullptr, &target)) ||
      FAILED(device->CreateTexture2D(&texture, nullptr, &back_buffer)) || FAILED(device->CreateQuery(&event, &finished)))
      return 40;

   const auto copy = [&](int count) {
      D3D11::BeginFrame(context.Get());
      for (int i = 0; i < count; ++i)
         context->CopyResource(target.Get(), source.Get());
   };
   const auto wait = [&] {
      context->End(finished.Get());
      while (context->GetData(finished.Get(), nullptr, 0, 0) == S_FALSE)
         std::this_thread::yield();
   };
   // Idle time, then the same work. `starved` has the GPU wait for the CPU halfway. Returns the longest time the work took, as seen by the CPU.
   const auto run_frames = [&](int count, bool starved) {
      double longest = 0.;
      for (int frame = 0; frame < count; ++frame)
      {
         D3D11::BeginFrame(deferred.Get()); // Not the GPU's work yet
         std::this_thread::sleep_for(IDLE_TIME);
         const auto start = Clock::now();
         copy(4);
         if (starved)
         {
            context->Flush();
            std::this_thread::sleep_for(IDLE_TIME);
            copy(4);
         }
         D3D11::SkipBackBufferWait(device.Get(), context.Get(), back_buffer.Get());
         D3D11::EndFrame(device.Get());
         wait();
         longest = std::max(longest, GetSeconds(start));
      }
      return longest;
   };

   run_frames(3, false);
   if (D3D11::GetBusySeconds())
      return 41;

   for (int pass = 0; pass < 2; ++pass)
   {
      D3D11::SetDevice(device.Get());
      if (D3D11::GetBusySeconds())
         return 42;
      for (const bool starved : {false, true})
      {
         const double longest = run_frames(5, starved);
         const auto busy = D3D11::GetBusySeconds();
         std::printf("D3D11 GPU busy %.2f ms, %.2f ms as seen by the CPU, %lld ms idle before%s\n", busy.value_or(0.) * 1000., longest * 1000., static_cast<long long>(IDLE_TIME.count()), starved ? " and within" : "");
         if (!busy || *busy > longest || (starved && *busy < std::chrono::duration<double>(IDLE_TIME).count()))
            return 43;
      }

      // More frames than can be pending, with the GPU behind: never waited for
      double ending = 0.;
      const auto start = Clock::now();
      for (int frame = 0; frame < 20; ++frame)
      {
         copy(8);
         context->Flush();
         const auto end = Clock::now();
         D3D11::EndFrame(device.Get());
         ending = std::max(ending, GetSeconds(end));
      }
      wait();
      const double total = GetSeconds(start);
      std::printf("D3D11 longest EndFrame %.2f ms, %.2f ms of work\n", ending * 1000., total * 1000.);
      if (ending > total / 4.)
         return 44;
      const double longest = run_frames(3, false);
      if (const auto busy = D3D11::GetBusySeconds(); !busy || *busy > longest)
         return 45;

      D3D11::SetDevice(nullptr);
      run_frames(2, false);
      if (D3D11::GetBusySeconds())
         return 46;
   }
   D3D11::ReleaseDeviceObjects(device.Get());
   return 0;
}
} // namespace

int TestGpuTime()
{
   using namespace Luma::Profile::GpuTime;
   if (const int result = TestD3D11())
      return result;
   ComPtr<IDXGIFactory4> factory;
   ComPtr<IDXGIAdapter> adapter;
   ComPtr<ID3D12Device> device;
   TestQueue direct, compute;
   if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
      FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || !Create(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, 4, direct) ||
      !Create(device.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE, 4, compute))
      return 30;

   const auto execute = [](const TestQueue& queue) {
      ID3D12CommandList* const lists[] = {queue.list.Get()};
      D3D12::Execute(queue.queue.Get(), 1, lists, &ExecuteNative);
   };
   // The same work each frame, then idle time. Returns the longest time the queues took, as seen by the CPU.
   const auto run_frames = [&](int count, int submissions, bool both) {
      double longest = 0.;
      for (int frame = 0; frame < count; ++frame)
      {
         const auto start = Clock::now();
         for (int i = 0; i < submissions; ++i)
         {
            execute(direct);
            if (both)
               execute(compute);
         }
         Wait(device.Get(), direct.queue.Get());
         Wait(device.Get(), compute.queue.Get());
         longest = std::max(longest, GetSeconds(start));
         std::this_thread::sleep_for(IDLE_TIME);
         D3D12::EndFrame();
      }
      return longest;
   };

   run_frames(1, 1, false);
   if (executed_lists != 1 || D3D12::GetBusySeconds())
      return 31;

   D3D12::SetDevice(device.Get());
   for (const auto& [submissions, both] : {std::pair{2, false}, std::pair{2, true}, std::pair{40, false}})
   {
      const double longest = run_frames(5, submissions, both);
      const auto busy = D3D12::GetBusySeconds();
      std::printf("GPU busy %.2f ms, %.2f ms as seen by the CPU, %lld ms idle\n", busy.value_or(0.) * 1000., longest * 1000., static_cast<long long>(IDLE_TIME.count()));
      if (executed_lists != 3 || !busy || *busy > longest)
         return 32;
   }

   D3D12::SetDevice(nullptr);
   run_frames(2, 1, false);
   if (executed_lists != 1 || D3D12::GetBusySeconds())
      return 33;
   D3D12::ReleaseDeviceObjects(device.Get());
   return 0;
}
