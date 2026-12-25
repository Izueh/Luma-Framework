#include "Effects/FrameGeneration/D3D12/D3D12XeLL.hpp"

#include <filesystem>
#include <mutex>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
#include <xell/xell.h>
#include <xell/xell_d3d12.h>
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace XeLL {

#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
namespace {

// libxell.dll's exports, loaded once and kept for the process (ignored by Luma's hooks)
struct Api
{
   decltype(&xellD3D12CreateContext) create_context = nullptr;
   decltype(&xellDestroyContext) destroy_context = nullptr;
   decltype(&xellSetSleepMode) set_sleep_mode = nullptr;
   decltype(&xellSleep) sleep = nullptr;
   decltype(&xellAddMarkerData) add_marker = nullptr;
   decltype(&xellGetVersion) get_version = nullptr;
   decltype(&xellSetLoggingCallback) set_logging_callback = nullptr;
};

std::once_flag api_once;
std::optional<Api> api;

void OnLog(const char* message, xell_logging_level_t level)
{
   if (!message)
      return;
   if (level >= XELL_LOGGING_LEVEL_ERROR)
      Log::Error("FG XeLL: {}", message);
   else
      Log::Warning("FG XeLL: {}", message);
}

const Api* LoadApi()
{
   std::call_once(api_once, [] {
      const std::filesystem::path local = System::Paths::GetRuntimeDirectory(L"XeSS", L"libxell.dll") / L"libxell.dll";
      HMODULE module = LoadLibraryW(local.c_str());
      if (!module)
         module = LoadLibraryW(L"libxell.dll");
      if (!module)
      {
         Log::Info("FG: libxell.dll not found, XeLL unavailable");
         return;
      }
      Hooks::Scope::AddIgnoredModule(module);
      const auto find = [module]<typename T>(T& target, const char* name) { target = reinterpret_cast<T>(GetProcAddress(module, name)); };
      Api loaded;
      find(loaded.create_context, "xellD3D12CreateContext");
      find(loaded.destroy_context, "xellDestroyContext");
      find(loaded.set_sleep_mode, "xellSetSleepMode");
      find(loaded.sleep, "xellSleep");
      find(loaded.add_marker, "xellAddMarkerData");
      find(loaded.get_version, "xellGetVersion");
      find(loaded.set_logging_callback, "xellSetLoggingCallback");
      if (!loaded.create_context || !loaded.destroy_context || !loaded.set_sleep_mode || !loaded.sleep || !loaded.add_marker)
      {
         Log::Warning("FG: libxell.dll is missing exports, XeLL unavailable");
         return;
      }
      api = loaded;
   });
   return api ? &*api : nullptr;
}

xell_context_handle_t GetContext(const State& state)
{
   return static_cast<xell_context_handle_t>(state.context);
}

void AddMarker(State& state, uint64_t frame_id, xell_latency_marker_type_t marker)
{
   api->add_marker(GetContext(state), uint32_t(frame_id), marker);
}
} // namespace
#endif

bool Load([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device)
{
   Unload(state);
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   Hooks::Scope::Guard scope;
   const Api* loaded = LoadApi();
   if (!loaded || !device)
      return false;
   xell_context_handle_t context = nullptr;
   if (const xell_result_t result = loaded->create_context(device, &context); result != XELL_RESULT_SUCCESS || !context)
   {
      Log::Info("FG: XeLL isn't supported on this device (result {})", int(result));
      return false;
   }
   state.context = context;
   if (loaded->set_logging_callback)
      loaded->set_logging_callback(context, XELL_LOGGING_LEVEL_WARNING, &OnLog);
   if (xell_version_t version = {}; loaded->get_version && loaded->get_version(&version) == XELL_RESULT_SUCCESS)
      Log::Info("FG: XeLL {}.{}.{} loaded", version.major, version.minor, version.patch);
   return true;
#else
   return false;
#endif
}

void Unload([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (state.context && api)
   {
      Hooks::Scope::Guard scope;
      api->destroy_context(GetContext(state));
   }
#endif
   state = {};
}

void SetMode([[maybe_unused]] State& state, [[maybe_unused]] LowLatencyMode mode)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.context || state.applied_mode == mode)
      return;
   const xell_sleep_params_t params = {
      .minimumIntervalUs = 0,
      .bLowLatencyMode = mode != LowLatencyMode::Off ? 1u : 0u,
      .bLowLatencyBoost = mode == LowLatencyMode::OnBoost ? 1u : 0u,
   };
   Hooks::Scope::Guard scope;
   if (const xell_result_t result = api->set_sleep_mode(GetContext(state), &params); result == XELL_RESULT_SUCCESS)
      state.applied_mode = mode;
   else if (state.logged_errors++ < 5)
      Log::Warning("FG XeLL: xellSetSleepMode failed (result {})", int(result));
#endif
}

void MarkPresentStart([[maybe_unused]] State& state, [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.context)
      return;
   // Luma only sees the present: the game's simulation and submission end there too
   Hooks::Scope::Guard scope;
   AddMarker(state, frame_id, XELL_SIMULATION_END);
   AddMarker(state, frame_id, XELL_RENDERSUBMIT_START);
   AddMarker(state, frame_id, XELL_RENDERSUBMIT_END);
   AddMarker(state, frame_id, XELL_PRESENT_START);
#endif
}

void MarkPresentEnd([[maybe_unused]] State& state, [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.context)
      return;
   Hooks::Scope::Guard scope;
   AddMarker(state, frame_id, XELL_PRESENT_END);
#endif
}

void Sleep([[maybe_unused]] State& state, [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   if (!state.context)
      return;
   Hooks::Scope::Guard scope;
   api->sleep(GetContext(state), uint32_t(frame_id));
   AddMarker(state, frame_id, XELL_SIMULATION_START);
#endif
}
} // namespace XeLL
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
