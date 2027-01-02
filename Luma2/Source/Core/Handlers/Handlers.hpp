#pragma once

#include <optional>
#include <string_view>
#include <utility>

#include "Common/Api.hpp"
#include "DeviceData/DeviceData.hpp"
#if LUMA_USE_UE
#include "Engine/UE/UnrealEngine.hpp"
#endif
#include "Game/GameRegistry.hpp"
#include "Handlers/DXGI/DXGIHandlers.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderStages.hpp"
#if DEVELOPMENT
#include "Trace/FrameCapture.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/CbufferTracker.hpp"
#endif
#include "UI/DXGI/DXGIOverlay.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Handlers {

template <Api api, typename Device, typename StartValidationFn, typename CreateCoreFn>
void HandlePostCreateDevice(Device* device, std::string_view details, StartValidationFn&& start_validation, CreateCoreFn&& create_core_objects)
{
   start_validation();
   if (details.empty())
      Log::Info("{}: device {} created ({} live)", GetName(api), static_cast<void*>(device), Hooks::DeviceProxy::GetCount());
   else
      Log::Info("{}: device {} created ({}, {} live)", GetName(api), static_cast<void*>(device), details, Hooks::DeviceProxy::GetCount());
   DeviceData* device_data = Devices::Create(device);
#if LUMA_USE_UE
   if (device_data)
      Engine::UE::CreateDeviceState(*device_data);
#endif
   Game::Registry::CreateDeviceData(device);
   Shaders::CreateStore(device, api);
   create_core_objects();
   if (device_data)
      Game::Registry::CallBoth(Game::Registry::GetEngineEvents().on_init_device, Game::Registry::GetEvents().on_init_device, *device_data);
}

template <Api api, typename Device, typename ReleaseCoreFn, typename StopValidationFn>
void HandleOnDeviceDestroyed(Device* device, ReleaseCoreFn&& release_core_objects, StopValidationFn&& stop_validation)
{
   Log::Info("{}: device {} released by the game ({} live)", GetName(api), static_cast<void*>(device), Hooks::DeviceProxy::GetCount());
   if (DeviceData* device_data = Devices::Find(device))
      Game::Registry::CallBoth(Game::Registry::GetEvents().on_destroy_device, Game::Registry::GetEngineEvents().on_destroy_device, *device_data);
   Game::Registry::DestroyDeviceData(device);
#if LUMA_USE_UE
   if (DeviceData* device_data = Devices::Find(device))
      Engine::UE::DestroyDeviceState(*device_data);
#endif
   if constexpr (api == Api::D3D11 || api == Api::D3D12)
   {
      UI::DXGI::DetachFromDevice(device);
      ForgetSwapchains(device);
   }
   release_core_objects();
   Shaders::DestroyStore(device);
   Resources::Samplers::DestroyDeviceState(device);
   Resources::Scaling::DestroyDeviceState(device);
   Devices::Destroy(device);
   stop_validation();
}

#if DEVELOPMENT
inline Trace::Capture::Outcome GetOutcome(Game::DrawResult result, bool skipped)
{
   if (skipped)
      return Trace::Capture::Outcome::SkippedByTrace;
   switch (result)
   {
   case Game::DrawResult::Skip: return Trace::Capture::Outcome::Skipped;
   case Game::DrawResult::Replaced: return Trace::Capture::Outcome::Replaced;
   default: return Trace::Capture::Outcome::Ran;
   }
}

template <bool IsDispatch, typename BeginCaptureFn, typename TrackCallFn, typename ReadAfterCallFn, typename EndCaptureFn, typename RunDrawFn>
bool HandleDrawOrDispatch(BeginCaptureFn&& begin_capture, TrackCallFn&& track_call, ReadAfterCallFn&& read_after_call, EndCaptureFn&& end_capture,
   RunDrawFn&& run_draw)
{
   constexpr Shaders::StageSet STAGES = IsDispatch ? Shaders::COMPUTE_STAGES : Shaders::GRAPHICS_STAGES;
   auto recording = Trace::Capture::IsCapturing() ? std::optional(begin_capture()) : std::nullopt;
   const auto tracked_luma = Trace::Track::IsActive() ? track_call(STAGES) : std::nullopt;
   Game::DrawResult result = Game::DrawResult::None;
   bool skipped = false;
   bool handled = run_draw(STAGES, result, skipped, recording ? &*recording : nullptr, tracked_luma);
   if (Trace::Readback::IsArmed())
      handled = read_after_call(STAGES, handled);
   if (recording)
      end_capture(std::move(*recording), GetOutcome(result, skipped));
   return handled;
}
#endif
} // namespace Handlers
} // namespace Luma
