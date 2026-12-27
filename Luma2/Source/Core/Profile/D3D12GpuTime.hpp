#pragma once

#include <optional>

#include <d3d12.h>

namespace Luma {
namespace Profile {
namespace GpuTime {
namespace D3D12 {

using ExecuteFunction = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists);

// Times what the device's direct and compute queues execute from now on, Luma's own work included. Null stops. Any thread.
void SetDevice(ID3D12Device* device);
// Submits the lists through `execute`, between two timestamps when their queue is timed
void Execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists, ExecuteFunction execute);
// Once per frame, on the presenting thread. Collects the frames the GPU has finished, without waiting for any.
void EndFrame();
// Seconds at least one queue was busy in the last finished frame: idle time (frame rate limit, VSync) isn't in it
std::optional<double> GetBusySeconds();
void ReleaseDeviceObjects(ID3D12Device* device);
} // namespace D3D12
} // namespace GpuTime
} // namespace Profile
} // namespace Luma
