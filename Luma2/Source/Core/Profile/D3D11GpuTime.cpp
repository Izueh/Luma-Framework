#include "Profile/D3D11GpuTime.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

#include <wrl/client.h>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Profile {
namespace GpuTime {
namespace D3D11 {
namespace {

// Constants
constexpr uint32_t MAX_PENDING_FRAMES = 8;

// Types
struct FrameQueries
{
   ComPtr<ID3D11Query> disjoint;
   ComPtr<ID3D11Query> begin;
   ComPtr<ID3D11Query> end;
   ComPtr<ID3D11Query> wait_begin;
   ComPtr<ID3D11Query> wait_end;
   bool has_wait = false;
};

// State
std::atomic<ID3D11Device*> timed_device = nullptr;
std::atomic<double> busy_seconds = 0.;
std::atomic<ID3D11DeviceContext*> waiting_context = nullptr; // The immediate context whose next work begins a frame
std::mutex mutex;
ID3D11Device* query_device = nullptr; // The one everything below is for
std::array<FrameQueries, MAX_PENDING_FRAMES> queries;
uint32_t ended_frames = 0;
uint32_t collected_frames = 0;
bool frame_open = false;
bool creation_failed = false;

// Helpers
// Under `mutex`
void Reset(ID3D11Device* device)
{
   waiting_context.store(nullptr, std::memory_order_relaxed);
   query_device = device;
   queries = {};
   ended_frames = collected_frames = 0;
   frame_open = creation_failed = false;
}

bool CreateQueries(ID3D11Device* device, FrameQueries& frame)
{
   const D3D11_QUERY_DESC disjoint = {.Query = D3D11_QUERY_TIMESTAMP_DISJOINT};
   const D3D11_QUERY_DESC timestamp = {.Query = D3D11_QUERY_TIMESTAMP};
   return SUCCEEDED(device->CreateQuery(&disjoint, &frame.disjoint)) && SUCCEEDED(device->CreateQuery(&timestamp, &frame.begin)) && SUCCEEDED(device->CreateQuery(&timestamp, &frame.wait_begin)) &&
      SUCCEEDED(device->CreateQuery(&timestamp, &frame.wait_end)) && SUCCEEDED(device->CreateQuery(&timestamp, &frame.end));
}

void CollectFrames(ID3D11DeviceContext* context)
{
   const auto read = [context](ID3D11Query* query, auto& data) { return context->GetData(query, &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK; };
   for (; collected_frames != ended_frames; ++collected_frames)
   {
      const FrameQueries& frame = queries[collected_frames % MAX_PENDING_FRAMES];
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {};
      uint64_t begin = 0, end = 0, wait_begin = 0, wait_end = 0;
      if (!read(frame.disjoint.Get(), disjoint) || !read(frame.begin.Get(), begin) || !read(frame.end.Get(), end) ||
         (frame.has_wait && (!read(frame.wait_begin.Get(), wait_begin) || !read(frame.wait_end.Get(), wait_end))))
         return;
      begin += wait_end - wait_begin;
      if (!disjoint.Disjoint && disjoint.Frequency && end > begin && timed_device.load(std::memory_order_relaxed) == query_device)
         busy_seconds.store(double(end - begin) / double(disjoint.Frequency), std::memory_order_relaxed);
   }
}
} // namespace

void SetDevice(ID3D11Device* device)
{
   if (timed_device.exchange(device, std::memory_order_relaxed) != device)
      busy_seconds.store(0., std::memory_order_relaxed);
}

void BeginFrame(ID3D11DeviceContext* context)
{
   if (context != waiting_context.load(std::memory_order_relaxed))
      return;
   std::scoped_lock lock(mutex);
   if (context != waiting_context.exchange(nullptr, std::memory_order_relaxed) || creation_failed || ended_frames - collected_frames == MAX_PENDING_FRAMES)
      return;
   Hooks::Scope::Guard scope;
   FrameQueries& frame = queries[ended_frames % MAX_PENDING_FRAMES];
   if (!frame.end && !CreateQueries(query_device, frame))
   {
      creation_failed = true;
      Log::Error("D3D11: couldn't create the GPU time queries, it isn't measured");
      return;
   }
   frame.has_wait = false;
   context->Begin(frame.disjoint.Get());
   context->End(frame.begin.Get());
   frame_open = true;
}

void SkipBackBufferWait(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* back_buffer)
{
   std::scoped_lock lock(mutex);
   FrameQueries& frame = queries[ended_frames % MAX_PENDING_FRAMES];
   if (!frame_open || query_device != device || frame.has_wait)
      return;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11RenderTargetView> view;
   if (FAILED(device->CreateRenderTargetView(back_buffer, nullptr, &view)))
      return;
   constexpr float BLACK[4] = {};
   context->End(frame.wait_begin.Get());
   context->Flush(); // The GPU can wait before a whole submission: the work so far goes in its own
   context->ClearRenderTargetView(view.Get(), BLACK);
   context->End(frame.wait_end.Get());
   frame.has_wait = true;
}

void EndFrame(ID3D11Device* device)
{
   const bool timed = timed_device.load(std::memory_order_relaxed) == device;
   std::scoped_lock lock(mutex);
   if (!device || (!timed && query_device != device))
      return;
   Hooks::Scope::Guard scope;
   if (query_device != device)
      Reset(device);
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(&context);
   if (frame_open)
   {
      const FrameQueries& frame = queries[ended_frames % MAX_PENDING_FRAMES];
      context->End(frame.end.Get());
      context->End(frame.disjoint.Get());
      ++ended_frames;
      frame_open = false;
   }
   if (!timed)
   {
      Reset(nullptr);
      return;
   }
   CollectFrames(context.Get());
   waiting_context.store(context.Get(), std::memory_order_relaxed);
}

std::optional<double> GetBusySeconds()
{
   const double seconds = busy_seconds.load(std::memory_order_relaxed);
   return seconds > 0. ? std::optional(seconds) : std::nullopt;
}

void ReleaseDeviceObjects(ID3D11Device* device)
{
   if (timed_device.load(std::memory_order_relaxed) == device)
      SetDevice(nullptr);
   std::scoped_lock lock(mutex);
   if (query_device == device)
      Reset(nullptr);
}
} // namespace D3D11
} // namespace GpuTime
} // namespace Profile
} // namespace Luma
