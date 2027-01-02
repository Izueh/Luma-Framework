#include "DeviceData/DeviceData.hpp"

#include <algorithm>
#include <mutex>

#include <Windows.h>

#include "Common/DeviceTable.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceScaling.hpp"

namespace Luma {
namespace {

int64_t GetQpcFrequency()
{
   static const int64_t FREQUENCY = [] {
      LARGE_INTEGER value = {};
      QueryPerformanceFrequency(&value);
      return value.QuadPart > 0 ? value.QuadPart : 1;
   }();
   return FREQUENCY;
}

int64_t GetQpcNow()
{
   LARGE_INTEGER value = {};
   QueryPerformanceCounter(&value);
   return value.QuadPart;
}

// Better than a fixed 1920x1080 until the swapchain is created.
uint2 GetScreenSize()
{
   return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};
}

void RescaleJitter(Camera& camera, uint2 previous, uint2 current)
{
   // Keep the same projection offset when converting a retained sample to the new render pixels.
   camera.jitter_pixels.x *= float(current.x) / float(std::max(previous.x, 1u));
   camera.jitter_pixels.y *= float(current.y) / float(std::max(previous.y, 1u));
}

DeviceTable<DeviceData> device_table;
} // namespace

DeviceData::DeviceData(Device device, const Resolutions& resolutions) : device(device), frame{.resolutions = resolutions}
{
}

Resolutions DeviceData::GetResolutions() const
{
   const std::shared_lock lock(frame_mutex);
   return frame.resolutions;
}

FrameInfo DeviceData::GetFrameInfo() const
{
   const std::shared_lock lock(frame_mutex);
   return frame;
}

DrawFrameInfo DeviceData::GetDrawFrameInfo() const
{
   const std::shared_lock lock(frame_mutex);
   return {frame.resolutions, passes[static_cast<uint32_t>(PassMarker::Sr)]};
}

void DeviceData::SetCamera(const Camera& camera)
{
   const std::unique_lock lock(frame_mutex);
   frame.camera = camera;
}

void DeviceData::MarkPass(PassMarker marker)
{
   {
      const std::unique_lock lock(frame_mutex);
      passes[static_cast<uint32_t>(marker)] = true;
   }
   if (marker == PassMarker::MainPostProcessing && Resources::Scaling::GetOptions().mode == Resources::Scaling::Mode::ViewportsOnly)
      Resources::Scaling::End(device);
}

void DeviceData::MarkPass(uint64_t hash)
{
   const std::unique_lock lock(frame_mutex);
   if (!std::ranges::contains(custom_passes, hash))
      custom_passes.push_back(hash);
}

bool DeviceData::HasPass(PassMarker marker) const
{
   const std::shared_lock lock(frame_mutex);
   return passes[static_cast<uint32_t>(marker)];
}

bool DeviceData::HasPass(uint64_t hash) const
{
   const std::shared_lock lock(frame_mutex);
   return std::ranges::contains(custom_passes, hash);
}

void DeviceData::SetOutputResolution(uint2 size)
{
   bool output_changed = false;
   {
      const std::unique_lock lock(frame_mutex);
      Resolutions& resolutions = frame.resolutions;
      output_changed = resolutions.output != size;
      if (!output_changed && resolutions.render == size && resolutions.previous_render == size && resolutions.swapchain == size)
         return;
      if (resolutions.render != size)
         RescaleJitter(frame.camera, resolutions.render, size);
      resolutions = {size, size, size, size, resolutions.display};
      Resources::LumaCBuffers::BumpSettingsStamp();
   }
   if (output_changed)
      Resources::Database::Invalidate(device, Resources::Database::Invalidation::SwapchainResize);
}

void DeviceData::SetSwapchainResolution(uint2 swapchain, uint2 display)
{
   const std::unique_lock lock(frame_mutex);
   Resolutions& resolutions = frame.resolutions;
   if (resolutions.swapchain == swapchain && resolutions.display == display)
      return;
   resolutions.swapchain = swapchain;
   resolutions.display = display;
   Resources::LumaCBuffers::BumpSettingsStamp();
}

void DeviceData::SetRenderResolution(uint2 size, const Camera* camera)
{
   {
      const std::unique_lock lock(frame_mutex);
      Resolutions& resolutions = frame.resolutions;
      if (camera)
         frame.camera = *camera;
      if (resolutions.render == size)
         return;
      if (!camera)
         RescaleJitter(frame.camera, resolutions.render, size);
      resolutions.previous_render = resolutions.render;
      resolutions.render = size;
      Resources::LumaCBuffers::BumpSettingsStamp();
   }
   Resources::Database::Invalidate(device, Resources::Database::Invalidation::RenderResolutionChange);
}

void DeviceData::SetRenderRange(const std::optional<RenderSizeRange>& range)
{
   const std::unique_lock lock(frame_mutex);
   frame.resolutions.render_range = range;
}

void DeviceData::AdvanceFrame()
{
   const int64_t now = GetQpcNow();
   const std::unique_lock lock(frame_mutex);
   frame.timing.frame_index++;
   if (last_present_qpc != 0 && now > last_present_qpc)
   {
      const float delta = float(double(now - last_present_qpc) / double(GetQpcFrequency()));
      frame.timing.time_delta = std::clamp(delta, 1e-4f, 1.f);
   }
   last_present_qpc = now;
   passes.fill(false);
   custom_passes.clear();
   frame.camera.camera_cut = false;
}

namespace Devices {

DeviceData* Create(Device device)
{
   return device_table.Emplace(Hooks::DeviceProxy::GetDeviceKey(device), device, DefaultResolutions());
}

void Destroy(Device device)
{
   device_table.Erase(Hooks::DeviceProxy::GetDeviceKey(device));
}

DeviceData* Find(Device device)
{
   return device_table.Find(Hooks::DeviceProxy::GetDeviceKey(device));
}

Resolutions DefaultResolutions()
{
   const uint2 size = GetScreenSize();
   return {size, size, size, size, size};
}
} // namespace Devices
} // namespace Luma
