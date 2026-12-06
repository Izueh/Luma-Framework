#pragma once

#include <array>

#include "quality_options.h"
#include "ssr_constants.h"

// The screen space reflections' rays past Ultra (Reflection Quality's tiers). The game traces them from each 2x2 pixel block at the render
// size: its ray generation ("0x23C95F9B") gives a block between MinSamples and MaxSamples rays by its roughness (b0 row 49, z and w; 1
// and 1 in the open world, 8 and 8 in the main menu) and splits them into two lists by roughness. The first list grows up from the ray
// buffer's start; the second down from blocks x MaxSamples, where its tracer finds it through the args pass ("0xE0D316BC", its b0 row 0,
// y). Both passes' constants are read from where the game uploaded them and bound from our own buffers with the tier's count.

// Rays per block at each tier; 0 keeps the game's
constexpr uint32_t kSsrRaysPerBlock[] = {0, 2, 4, 8};
// The most the game itself traces, in the main menu: the shaders are known to work up to it
constexpr uint32_t kSsrGameMaxRaysPerBlock = 8;
// The game's ray buffer, at every Resolution Scale (measured at 1440p, 50 to 200%)
constexpr uint64_t kSsrGameRayBufferSize = 7372800;

// Rays per block that fit both the ray buffer and one dispatch: the tracers run ceil(rays / 64) thread groups in one dimension, and D3D11
// allows 65,535 (more is undefined: a lost dispatch or a device reset). Any list can get every ray, so both bound the total. Rounded down.
// The group count is computed on the GPU, so it can't be checked when it's made: this bounds the worst case instead.
constexpr uint32_t GetMaxSsrRaysPerBlock(uint64_t blocks, uint64_t ray_buffer_size)
{
   constexpr uint64_t kThreadsPerGroup = 64; // The tracers' thread groups
   constexpr uint64_t kMaxRaysPerDispatch = uint64_t(D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) * kThreadsPerGroup;
   if (blocks == 0)
      return 0;
   return uint32_t((std::min)(ray_buffer_size, kMaxRaysPerDispatch) / blocks);
}

static_assert(std::size(kSsrRaysPerBlock) == size_t(kTierCount), "One ray count per tier");
static_assert(kSsrRaysPerBlock[1] < kSsrRaysPerBlock[2] && kSsrRaysPerBlock[2] < kSsrRaysPerBlock[3], "Each tier traces more rays");
static_assert(kSsrRaysPerBlock[kTierCount - 1] <= kSsrGameMaxRaysPerBlock, "No more rays than the game's shaders are known to handle");
// At 1440p and 100% (1280 x 720 blocks) Ultra++ fits, and Ultra+++ is capped to it by the dispatch limit until the tracers dispatch in 2D
static_assert(GetMaxSsrRaysPerBlock(1280 * 720, kSsrGameRayBufferSize) == kSsrRaysPerBlock[2], "The 1440p limits changed");

class SsrRays
{
public:
   // At every compute dispatch on the immediate context: the ray generation and the args pass with the tier's rays. "Replaced" if it
   // dispatched them itself, "None" to let the game's dispatch run as is.
   DrawOrDispatchOverrideType OnDispatch(ID3D11DeviceContext* context, CameraCapture& capture, const ShaderHashesList<OneShaderPerPipeline>& hashes, int tier, const std::function<void()>& draw);

private:
   static constexpr uint32_t kRayGenerationHash = 0x23C95F9B;
   static constexpr uint32_t kArgumentsHash = 0xE0D316BC;

   // The ray generation's raise this frame, for the args pass that follows it: where the second list ends (blocks x MaxSamples)
   struct Raise
   {
      uint32_t game_end = 0;
      uint32_t end = 0; // 0 if none
   };

   // The count last logged for one ray buffer: the game alternates between two, with different caps
   struct LoggedCount
   {
      uint64_t ray_buffer_size = 0;
      uint32_t count = 0;
   };

   bool DispatchRayGeneration(ID3D11DeviceContext1* context, CameraCapture& capture, int tier, const std::function<void()>& draw);
   bool DispatchArguments(ID3D11DeviceContext1* context, CameraCapture& capture, const std::function<void()>& draw);
   static uint64_t GetRayBufferSize(ID3D11DeviceContext* context);
   void LogCount(uint32_t count, uint32_t wanted, const SsrConstants::Rows& rows, uint64_t ray_buffer_size);

   ComPtr<ID3D11Buffer> ray_generation_buffer;
   ComPtr<ID3D11Buffer> arguments_buffer;
   Raise raise;
   bool broken = false; // The args pass's constant wasn't the expected one: no more raises
   std::array<LoggedCount, 2> logged = {};
   size_t next_logged = 0;
};

inline DrawOrDispatchOverrideType SsrRays::OnDispatch(ID3D11DeviceContext* context, CameraCapture& capture, const ShaderHashesList<OneShaderPerPipeline>& hashes, int tier, const std::function<void()>& draw)
{
   const bool ray_generation = hashes.Contains(kRayGenerationHash, ShaderStages::Compute);
   const bool arguments = hashes.Contains(kArgumentsHash, ShaderStages::Compute);
   ComPtr<ID3D11DeviceContext1> context1;
   if ((!ray_generation && !arguments) || FAILED(context->QueryInterface(context1.put())))
      return DrawOrDispatchOverrideType::None;
   bool dispatched = false;
   if (ray_generation)
      dispatched = DispatchRayGeneration(context1.get(), capture, tier, draw);
   else
      dispatched = DispatchArguments(context1.get(), capture, draw);
   if (dispatched)
      return DrawOrDispatchOverrideType::Replaced;
   return DrawOrDispatchOverrideType::None;
}

// MinSamples and MaxSamples raised to the tier's count, as far as the ray buffer and the dispatch limit allow. Never lowered.
inline bool SsrRays::DispatchRayGeneration(ID3D11DeviceContext1* context, CameraCapture& capture, int tier, const std::function<void()>& draw)
{
   raise = {};
   const uint32_t wanted = kSsrRaysPerBlock[tier];
   if (wanted == 0 || broken)
      return false;
   const SsrConstants::GameBinding games = SsrConstants::GetGameBinding(context);
   SsrConstants::Rows rows = {};
   if (!SsrConstants::ReadRows(capture, games, rows))
      return false;
   const uint64_t blocks = uint64_t(rows[45][2]) * rows[45][3];
   const uint64_t ray_buffer_size = GetRayBufferSize(context);
   const uint32_t count = (std::min)(wanted, GetMaxSsrRaysPerBlock(blocks, ray_buffer_size));
   uint32_t& min_samples = rows[49][2];
   uint32_t& max_samples = rows[49][3];
   if (min_samples >= count && max_samples >= count)
      return false;
   const uint32_t game_max_samples = max_samples;
   min_samples = (std::max)(min_samples, count);
   max_samples = (std::max)(max_samples, count);
   if (!SsrConstants::Upload(context, ray_generation_buffer, rows, sizeof(rows)))
      return false;
   LogCount(count, wanted, rows, ray_buffer_size);
   raise = {.game_end = uint32_t(blocks * game_max_samples), .end = uint32_t(blocks * max_samples)};
   SsrConstants::DispatchWith(context, ray_generation_buffer.get(), games, draw);
   return true;
}

// The second list's end moved with MaxSamples. The game's value has to be the one the ray generation used; anything else means another
// layout, so the raises stop (this frame's second list is lost).
inline bool SsrRays::DispatchArguments(ID3D11DeviceContext1* context, CameraCapture& capture, const std::function<void()>& draw)
{
   const Raise pending = raise;
   raise = {};
   if (pending.end == 0)
      return false;
   const SsrConstants::GameBinding games = SsrConstants::GetGameBinding(context);
   SsrConstants::Row row = {};
   if (games.constant_count < 1 || !SsrConstants::Read(capture, games, row, sizeof(row)) || row[1] != pending.game_end)
   {
      broken = true;
      Luma::Utils::Log::Warning("Heat: the reflections' args pass didn't have the expected constant ({} for {}), so their rays stay the game's", row[1], pending.game_end);
      return false;
   }
   row[1] = pending.end;
   if (!SsrConstants::Upload(context, arguments_buffer, row, sizeof(row)))
   {
      broken = true;
      return false;
   }
   SsrConstants::DispatchWith(context, arguments_buffer.get(), games, draw);
   return true;
}

// The ray generation's ray buffer ("u2"), in rays. 0 if it can't be read.
inline uint64_t SsrRays::GetRayBufferSize(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11UnorderedAccessView> ray_buffer;
   context->CSGetUnorderedAccessViews(2, 1, ray_buffer.put());
   if (!ray_buffer)
      return 0;
   D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
   ray_buffer->GetDesc(&desc);
   if (desc.ViewDimension != D3D11_UAV_DIMENSION_BUFFER)
      return 0;
   return desc.Buffer.NumElements;
}

// When a ray buffer's count changes, before it's dispatched (so a crash right after it is explained in the log), with what capped it
inline void SsrRays::LogCount(uint32_t count, uint32_t wanted, const SsrConstants::Rows& rows, uint64_t ray_buffer_size)
{
   LoggedCount* entry = nullptr;
   for (LoggedCount& candidate : logged)
   {
      if (candidate.ray_buffer_size == ray_buffer_size)
         entry = &candidate;
   }
   if (entry && entry->count == count)
      return;
   if (!entry)
   {
      entry = &logged[next_logged];
      next_logged = (next_logged + 1) % logged.size();
   }
   *entry = {.ray_buffer_size = ray_buffer_size, .count = count};
   if (count < wanted)
      Luma::Utils::Log::Info("Heat: screen space reflections at {} rays per 2x2 block, capped from {} by the {} ray buffer and the 65,535 thread groups of a dispatch ({} x {} blocks)", count, wanted, ray_buffer_size, rows[45][2], rows[45][3]);
   else
      Luma::Utils::Log::Info("Heat: screen space reflections at {} rays per 2x2 block ({} x {} blocks)", count, rows[45][2], rows[45][3]);
}
