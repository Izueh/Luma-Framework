#pragma once

#include "compute_shaders.h"
#include "quality_options.h"
#include "ssr_constants.h"

// The screen space reflections' temporal filter past Ultra (Reflection Quality's tiers). The game's ("0xF1114E61") blends each frame's
// reflections into its history with the weight in b0 row 53 z, about 0.998 in the open world, and clamps the history softly to the box of
// 4 pixels, letting up to 60% of it through unclamped: some 16 to 40 frames of history that smear the waves of deep water. The tiers run
// ours instead ("Luma_NFSHeat_SsrFilter.hlsl", with the game's bindings), which clips the history to each pixel's neighbourhood and takes
// 1 / N of the current frame, with the tier's N written into row 53 z as the weight 1 - 1/N. Without our shader the game's runs with that
// weight.
constexpr uint32_t kSsrFilterShader = "Heat SSR Filter CS"_h;

// The history at each tier, as the N of the weight 1 - 1/N; 0 keeps the game's filter and weight
constexpr float kSsrHistoryFrames[] = {0.f, 32.f, 32.f, 32.f};

static_assert(std::size(kSsrHistoryFrames) == size_t(kTierCount), "One history per tier");

class SsrHistory
{
public:
   // At every compute dispatch on the immediate context: the temporal filter with the tier's history, through our shader if core
   // compiled it. "Replaced" if it dispatched it itself, "None" to let the game's dispatch run as is.
   DrawOrDispatchOverrideType OnDispatch(ID3D11DeviceContext* context, const DeviceData& device_data, CameraCapture& capture, const ShaderHashesList<OneShaderPerPipeline>& hashes, int tier, const std::function<void()>& draw);

private:
   static constexpr uint32_t kTemporalFilterHash = 0xF1114E61;

   static bool ShortenHistory(SsrConstants::Rows& rows, float frames);
   static void DispatchFilter(ID3D11DeviceContext* context, ID3D11ComputeShader* filter, const std::function<void()>& dispatch);
   void LogMissingFilter(ID3D11ComputeShader* filter);

   ComPtr<ID3D11Buffer> buffer;
   bool logged_missing_filter = false;
};

inline DrawOrDispatchOverrideType SsrHistory::OnDispatch(ID3D11DeviceContext* context, const DeviceData& device_data, CameraCapture& capture, const ShaderHashesList<OneShaderPerPipeline>& hashes, int tier, const std::function<void()>& draw)
{
   const float frames = kSsrHistoryFrames[tier];
   ComPtr<ID3D11DeviceContext1> context1;
   if (frames <= 0.f || !hashes.Contains(kTemporalFilterHash, ShaderStages::Compute) || FAILED(context->QueryInterface(context1.put())))
      return DrawOrDispatchOverrideType::None;
   const SsrConstants::GameBinding games = SsrConstants::GetGameBinding(context1.get());
   SsrConstants::Rows rows = {};
   if (!SsrConstants::ReadRows(capture, games, rows) || !ShortenHistory(rows, frames) || !SsrConstants::Upload(context1.get(), buffer, rows, sizeof(rows)))
      return DrawOrDispatchOverrideType::None;
   const ComPtr<ID3D11ComputeShader> filter = FindComputeShader(device_data, kSsrFilterShader);
   LogMissingFilter(filter.get());
   SsrConstants::DispatchWith(context1.get(), buffer.get(), games, [&]()
      { DispatchFilter(context, filter.get(), draw); });
   return DrawOrDispatchOverrideType::Replaced;
}

// The history's weight for N frames, 1 - 1/N. Never longer than the game's (a lower weight, such as its reset after a camera cut, stays).
inline bool SsrHistory::ShortenHistory(SsrConstants::Rows& rows, float frames)
{
   const float weight = 1.f - 1.f / frames;
   if (SsrConstants::GetFloat(rows[53][2]) <= weight)
      return false;
   SsrConstants::SetFloat(rows[53][2], weight);
   return true;
}

// The game's dispatch, with our filter in place of its shader if there is one; its shader is put back after
inline void SsrHistory::DispatchFilter(ID3D11DeviceContext* context, ID3D11ComputeShader* filter, const std::function<void()>& dispatch)
{
   if (!filter)
   {
      dispatch();
      return;
   }
   ComPtr<ID3D11ComputeShader> game_filter;
   context->CSGetShader(game_filter.put(), nullptr, nullptr);
   context->CSSetShader(filter, nullptr, 0);
   dispatch();
   context->CSSetShader(game_filter.get(), nullptr, 0);
}

// Once, if the tiers run without our filter (its shader isn't compiled): then they get the game's, at the tier's weight
inline void SsrHistory::LogMissingFilter(ID3D11ComputeShader* filter)
{
   if (filter || logged_missing_filter)
      return;
   logged_missing_filter = true;
   Luma::Utils::Log::Warning("Heat: the reflections' filter shader (Luma_NFSHeat_SsrFilter.hlsl) isn't compiled, so Reflection Quality's tiers use the game's filter");
}
