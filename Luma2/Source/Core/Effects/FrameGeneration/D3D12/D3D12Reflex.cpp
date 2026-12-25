#include "Effects/FrameGeneration/D3D12/D3D12Reflex.hpp"

#include <utility>

#include "Effects/FrameGeneration/D3D12/D3D12Streamline.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Reflex {

bool Load([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   state.set_options = Streamline::GetFeatureFunction<PFun_slReflexSetOptions>(sl::kFeatureReflex, "slReflexSetOptions");
   state.sleep = Streamline::GetFeatureFunction<PFun_slReflexSleep>(sl::kFeatureReflex, "slReflexSleep");
   state.set_marker = Streamline::GetFeatureFunction<PFun_slPCLSetMarker>(sl::kFeaturePCL, "slPCLSetMarker");
   const auto get_state = Streamline::GetFeatureFunction<PFun_slReflexGetState>(sl::kFeatureReflex, "slReflexGetState");
   sl::ReflexState info;
   return state.set_options && state.sleep && state.set_marker && get_state && get_state(info) == sl::Result::eOk && info.lowLatencyAvailable;
#else
   return false;
#endif
}

void Unload([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (state.set_options && state.applied_mode && state.applied_mode != LowLatencyMode::Off)
      SetMode(state, LowLatencyMode::Off);
#endif
   state = {};
}

bool SetMode([[maybe_unused]] State& state, [[maybe_unused]] LowLatencyMode mode)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (state.applied_mode == mode)
      return true;
   sl::ReflexOptions options;
   switch (mode)
   {
   case LowLatencyMode::Off: options.mode = sl::ReflexMode::eOff; break;
   case LowLatencyMode::On: options.mode = sl::ReflexMode::eLowLatency; break;
   case LowLatencyMode::OnBoost: options.mode = sl::ReflexMode::eLowLatencyWithBoost; break;
   case LowLatencyMode::Count: return false;
   }
   if (const sl::Result result = state.set_options(options); result != sl::Result::eOk)
   {
      if (std::exchange(state.failed_mode, mode) != mode)
         Log::Warning("FG Reflex: slReflexSetOptions failed ({})", int(result));
      state.applied_mode.reset();
      return false;
   }
   state.applied_mode = mode;
   state.failed_mode.reset();
   return true;
#else
   return false;
#endif
}

void MarkPresentStart([[maybe_unused]] State& state, [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   // Luma only sees the present: the game's simulation and submission end there too (as XeLL is told)
   if (const sl::FrameToken* token = GetFrameToken(state, frame_id))
   {
      for (const sl::PCLMarker marker : {sl::PCLMarker::eSimulationEnd, sl::PCLMarker::eRenderSubmitStart, sl::PCLMarker::eRenderSubmitEnd,
              sl::PCLMarker::ePresentStart})
         state.set_marker(marker, *token);
   }
#endif
}

void MarkPresentEnd([[maybe_unused]] State& state, [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (const sl::FrameToken* token = GetFrameToken(state, frame_id))
      state.set_marker(sl::PCLMarker::ePresentEnd, *token);
#endif
}

void Sleep([[maybe_unused]] State& state, [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   const sl::FrameToken* token = state.set_marker ? GetFrameToken(state, frame_id) : nullptr;
   if (!token)
      return;
   if (state.applied_mode && state.applied_mode != LowLatencyMode::Off)
      state.sleep(*token);
   // The next frame's simulation starts once the sleep returns (PCL latency stats need it with Reflex off too)
   state.set_marker(sl::PCLMarker::eSimulationStart, *token);
#endif
}

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
const sl::FrameToken* GetFrameToken(State& state, uint64_t frame_id)
{
   uint32_t index = uint32_t(frame_id);
   if (!state.token || state.frame_index != index)
   {
      state.token = nullptr;
      if (Streamline::GetApi().get_frame_token(state.token, &index) != sl::Result::eOk)
         return nullptr;
      state.frame_index = index;
   }
   return state.token;
}
#endif
} // namespace Reflex
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
