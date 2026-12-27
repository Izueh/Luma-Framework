#pragma once

#include <optional>

#include <d3d11.h>

namespace Luma {
namespace Profile {
namespace GpuTime {
namespace D3D11 {

// Times the device's frames from the next EndFrame() on. Null stops. Any thread.
void SetDevice(ID3D11Device* device);
// Before any GPU work. Only the first call after EndFrame(), on the timed device's immediate context, does anything.
void BeginFrame(ID3D11DeviceContext* context);
// Before the first write to the real back buffer, which is cleared. With VSync and the flip model, that's where the GPU waits for the display to be done
// with the buffer, in the middle of the frame's work: takes that wait out of the frame's time.
void SkipBackBufferWait(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Resource* back_buffer);
// Right before each present of the device, on the thread that owns its immediate context. Collects the frames the GPU has finished, without waiting for any.
void EndFrame(ID3D11Device* device);
// Seconds between the first and the last GPU work of the last finished frame: the idle time around the present (frame rate limit, VSync) isn't in it.
// The time the GPU waits for the CPU between the two is.
std::optional<double> GetBusySeconds();
void ReleaseDeviceObjects(ID3D11Device* device);
} // namespace D3D11
} // namespace GpuTime
} // namespace Profile
} // namespace Luma
