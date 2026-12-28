#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <vector>

#include "Common/Device.hpp"
#include "Common/Math.hpp"

namespace Luma {
namespace Game {

struct GameDeviceData;
}

namespace Engine {
namespace UE {

struct State;
}
} // namespace Engine

struct RenderSizeRange
{
   uint2 min;
   uint2 max;
};

// Kept distinct: output and swapchain are equal unless Luma presents at another size
struct Resolutions
{
   uint2 output = {1, 1}; // The back buffer the game asked for, what upscaling targets
   uint2 render = {1, 1}; // What the game renders the scene at, the output until something sets it
   uint2 previous_render = {1, 1};
   uint2 swapchain = {1, 1}; // The real buffers Luma presents
   uint2 display = {1, 1}; // The mode of the monitor the window is on
   std::optional<RenderSizeRange> render_range; // Dynamic resolution's, none when the render resolution is fixed
};

struct Camera
{
   Math::float2 jitter_pixels = {0.f, 0.f}; // Subpixel jitter in [-0.5, 0.5] pixel space
   Math::float2 mvs_scale = {1.f, 1.f};
   float vert_fov = 0.f; // Radians, 0 if unknown
   float near_plane = 0.01f; // Meters
   float far_plane = 1000.f; // Meters
   float pre_exposure = 0.f; // Ignored when 0
   bool camera_cut = false;
   // Optional row-major DirectX matrices (un-jittered) for Frame Generation; synthesized from FOV/near/far when has_matrices is false
   bool has_matrices = false;
   float world_to_view[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float view_to_clip[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float clip_to_prev_clip[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float prev_clip_to_clip[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
};

struct Timing
{
   uint64_t frame_index = 0;
   float time_delta = 1.f / 60.f; // Seconds
};

struct FrameInfo
{
   Resolutions resolutions;
   Camera camera;
   Timing timing;
};

struct DrawFrameInfo
{
   Resolutions resolutions;
   bool drew_sr = false;
};

enum class PassMarker : uint8_t
{
   Taa,
   Sr,
   Upscaling,
   MainPostProcessing,
   Count,
};

// The presenting thread and draw workers share this device's frame state.
struct DeviceData
{
   Device device;
   Game::GameDeviceData* game = nullptr;
   Engine::UE::State* ue = nullptr;

   DeviceData(Device device, const Resolutions& resolutions);

   Resolutions GetResolutions() const;
   FrameInfo GetFrameInfo() const;
   DrawFrameInfo GetDrawFrameInfo() const;
   void SetCamera(const Camera& camera);
   void MarkPass(PassMarker marker);
   void MarkPass(uint64_t hash);
   bool HasPass(PassMarker marker) const;
   bool HasPass(uint64_t hash) const;

   // The game's back buffer size: render, previous_render and swapchain follow it until changed. Marks LumaSettings dirty and invalidates SwapchainResize runtime textures when changed.
   void SetOutputResolution(uint2 size);
   // Marks LumaSettings dirty when changed.
   void SetSwapchainResolution(uint2 swapchain, uint2 display);
   // From SR or TAA. Marks LumaSettings dirty and invalidates RenderResolutionChange runtime textures when changed. The camera is published in the same frame update.
   void SetRenderResolution(uint2 size, const Camera* camera = nullptr);
   void SetRenderRange(const std::optional<RenderSizeRange>& range);

   // Presenting thread: advances frame_index/time_delta and resets per-frame pass flags and camera_cut
   void AdvanceFrame();

private:
   // May be acquired inside a feature's lock. Released before resource invalidation or callbacks.
   mutable std::shared_mutex frame_mutex;
   FrameInfo frame;
   std::array<bool, static_cast<uint32_t>(PassMarker::Count)> passes = {};
   std::vector<uint64_t> custom_passes;
   int64_t last_present_qpc = 0;
};

namespace Devices {

// Before Core's objects; resolutions start at the screen size until a swapchain supplies them.
DeviceData* Create(Device device);
void Destroy(Device device);
// Any thread, the device or the game's proxy of it. Null for a device Luma doesn't know.
DeviceData* Find(Device device);
// Screen-sized fallback for a device whose resolutions are unknown.
Resolutions DefaultResolutions();
} // namespace Devices
} // namespace Luma
