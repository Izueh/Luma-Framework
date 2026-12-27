#include "Profile/D3D12GpuTime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Hooks/DepthGuard.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Profile {
namespace GpuTime {
namespace D3D12 {
namespace {

// Constants
constexpr uint32_t POOL_SUBMISSIONS = 32;

// Types
struct Interval
{
   uint64_t begin = 0;
   uint64_t end = 0;
};

struct TimestampLists
{
   ComPtr<ID3D12GraphicsCommandList> begin;
   ComPtr<ID3D12GraphicsCommandList> end;
};

// Recorded once and executed again once the GPU is done with them
struct Pool
{
   ComPtr<ID3D12QueryHeap> queries;
   ComPtr<ID3D12Resource> readback;
   ComPtr<ID3D12CommandAllocator> allocator;
   std::array<TimestampLists, POOL_SUBMISSIONS> lists;
   const Interval* intervals = nullptr; // `readback`, mapped for its lifetime
};

struct Submission
{
   std::shared_ptr<Pool> pool;
   uint32_t index = 0;
   bool compute = false;
};

// In the queue's private data
struct Queue
{
   ComPtr<ID3D12Fence> fence;
   uint64_t fence_value = 0; // Under `mutex`
   uint64_t frequency = 0; // 0 when it isn't timed
   ID3D12Device* device = nullptr;
   bool compute = false;
};

struct FenceWait
{
   ComPtr<ID3D12Fence> fence;
   uint64_t value = 0;
};

struct Frame
{
   std::vector<Submission> submissions;
   std::vector<ComPtr<ID3D12CommandQueue>> queues; // Until the frame ends
   std::vector<FenceWait> waits;
   uint64_t frequency = 0;
};

// State
std::atomic<ID3D12Device*> timed_device = nullptr;
std::atomic<double> busy_seconds = 0.;
std::mutex mutex;
ID3D12Device* pool_device = nullptr; // The one everything below is for
std::array<std::vector<Submission>, 2> free_submissions; // Direct, compute
Frame current_frame;
std::deque<Frame> pending_frames;
bool creation_failed = false;
thread_local uint32_t execute_depth = 0;

// Helpers
// Under `mutex`
void Reset(ID3D12Device* device)
{
   pool_device = device;
   free_submissions = {};
   current_frame = {};
   pending_frames.clear();
   creation_failed = false;
}

Queue* GetQueue(ID3D12CommandQueue* queue)
{
   if (Queue* state = Hooks::Lifetime::GetState<Queue>(queue))
      return state;
   return Hooks::Lifetime::GetOrCreateState<Queue>(queue, [&] {
      Hooks::Scope::Guard scope;
      auto* state = new Queue;
      const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
      ComPtr<ID3D12Device> device;
      if ((type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) || FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) ||
         FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence))) || FAILED(queue->GetTimestampFrequency(&state->frequency)))
         return state;
      state->device = device.Get();
      state->compute = type == D3D12_COMMAND_LIST_TYPE_COMPUTE;
      return state;
   });
}

std::shared_ptr<Pool> CreatePool(ID3D12Device* device, bool compute)
{
   Hooks::Scope::Guard scope;
   auto pool = std::make_shared<Pool>();
   const D3D12_COMMAND_LIST_TYPE type = compute ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
   const D3D12_QUERY_HEAP_DESC queries = {.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = POOL_SUBMISSIONS * 2};
   const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
   const D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
      .Width = POOL_SUBMISSIONS * sizeof(Interval),
      .Height = 1,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .SampleDesc = {.Count = 1},
      .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   void* mapped = nullptr;
   if (FAILED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&pool->queries))) ||
      FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&pool->readback))) ||
      FAILED(pool->readback->Map(0, nullptr, &mapped)) || FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&pool->allocator))))
      return nullptr;
   pool->intervals = static_cast<const Interval*>(mapped);
   for (uint32_t i = 0; i < POOL_SUBMISSIONS; ++i)
   {
      auto& [begin, end] = pool->lists[i];
      if (FAILED(device->CreateCommandList(0, type, pool->allocator.Get(), nullptr, IID_PPV_ARGS(&begin))))
         return nullptr;
      begin->EndQuery(pool->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * 2);
      if (FAILED(begin->Close()) || FAILED(device->CreateCommandList(0, type, pool->allocator.Get(), nullptr, IID_PPV_ARGS(&end))))
         return nullptr;
      end->EndQuery(pool->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * 2 + 1);
      end->ResolveQueryData(pool->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * 2, 2, pool->readback.Get(), i * sizeof(Interval));
      if (FAILED(end->Close()))
         return nullptr;
   }
   return pool;
}

std::optional<Submission> AcquireSubmission(const Queue& queue)
{
   std::scoped_lock lock(mutex);
   if (pool_device != queue.device)
      Reset(queue.device);
   std::vector<Submission>& available = free_submissions[queue.compute];
   if (available.empty() && !creation_failed)
   {
      if (const std::shared_ptr<Pool> pool = CreatePool(queue.device, queue.compute))
      {
         for (uint32_t i = 0; i < POOL_SUBMISSIONS; ++i)
            available.push_back({pool, i, queue.compute});
      }
      else
      {
         creation_failed = true;
         Log::Error("D3D12: couldn't create the GPU time queries, it isn't measured");
      }
   }
   if (available.empty())
      return std::nullopt;
   Submission submission = std::move(available.back());
   available.pop_back();
   return submission;
}

// Queues can run at the same time, so it's the time covered by any of the intervals
uint64_t GetCoveredTicks(std::vector<Interval>& intervals)
{
   std::ranges::sort(intervals, {}, &Interval::begin);
   uint64_t covered = 0, covered_until = 0;
   for (const Interval& interval : intervals)
   {
      const uint64_t begin = std::max(interval.begin, covered_until);
      if (interval.end <= begin)
         continue;
      covered += interval.end - begin;
      covered_until = interval.end;
   }
   return covered;
}
} // namespace

void SetDevice(ID3D12Device* device)
{
   if (timed_device.exchange(device, std::memory_order_relaxed) != device)
      busy_seconds.store(0., std::memory_order_relaxed);
}

void Execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists, ExecuteFunction execute)
{
   const Hooks::DepthGuard guard(execute_depth);
   ID3D12Device* const device = timed_device.load(std::memory_order_relaxed);
   Queue* const state = device && count > 0 && guard.IsOutermost() ? GetQueue(queue) : nullptr;
   std::optional<Submission> submission;
   if (state && state->frequency && state->device == device)
      submission = AcquireSubmission(*state);
   if (!submission)
   {
      execute(queue, count, command_lists);
      return;
   }

   // One submission: a wait before it, for a present or another queue, is over by the first timestamp
   const auto& [begin, end] = submission->pool->lists[submission->index];
   std::vector<ID3D12CommandList*> timed_lists;
   timed_lists.reserve(count + 2);
   timed_lists.push_back(begin.Get());
   timed_lists.insert(timed_lists.end(), command_lists, command_lists + count);
   timed_lists.push_back(end.Get());
   execute(queue, UINT(timed_lists.size()), timed_lists.data());

   std::scoped_lock lock(mutex);
   if (pool_device != state->device)
      return;
   current_frame.submissions.push_back(std::move(*submission));
   current_frame.frequency = state->frequency;
   if (std::ranges::find(current_frame.queues, queue, &ComPtr<ID3D12CommandQueue>::Get) == current_frame.queues.end())
      current_frame.queues.emplace_back(queue);
}

void EndFrame()
{
   std::scoped_lock lock(mutex);
   if (!current_frame.submissions.empty())
   {
      for (const ComPtr<ID3D12CommandQueue>& queue : current_frame.queues)
      {
         Queue& state = *GetQueue(queue.Get());
         queue->Signal(state.fence.Get(), ++state.fence_value);
         current_frame.waits.push_back({state.fence, state.fence_value});
      }
      current_frame.queues.clear();
      pending_frames.push_back(std::exchange(current_frame, {}));
   }

   std::vector<Interval> intervals;
   while (!pending_frames.empty() && std::ranges::all_of(pending_frames.front().waits, [](const FenceWait& wait) { return wait.fence->GetCompletedValue() >= wait.value; }))
   {
      Frame& frame = pending_frames.front();
      intervals.clear();
      for (Submission& submission : frame.submissions)
      {
         intervals.push_back(submission.pool->intervals[submission.index]);
         const bool compute = submission.compute;
         free_submissions[compute].push_back(std::move(submission));
      }
      if (timed_device.load(std::memory_order_relaxed))
         busy_seconds.store(double(GetCoveredTicks(intervals)) / double(frame.frequency), std::memory_order_relaxed);
      pending_frames.pop_front();
   }
}

std::optional<double> GetBusySeconds()
{
   const double seconds = busy_seconds.load(std::memory_order_relaxed);
   return seconds > 0. ? std::optional(seconds) : std::nullopt;
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   if (timed_device.load(std::memory_order_relaxed) == device)
      SetDevice(nullptr);
   std::scoped_lock lock(mutex);
   if (pool_device == device)
      Reset(nullptr);
}
} // namespace D3D12
} // namespace GpuTime
} // namespace Profile
} // namespace Luma
