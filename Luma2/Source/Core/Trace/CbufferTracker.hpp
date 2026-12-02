#pragma once

#if DEVELOPMENT
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderStages.hpp"

// Constant buffer tracking: one cbuffer slot of one shader, read again every frame after a capture, so its live values and
// what changes in them can be watched. Development builds; the draw path asks IsActive() (a relaxed load) and does nothing else
// while nothing is tracked.
namespace Luma {
namespace Trace {
namespace Track {
struct Target
{
   uint32_t hash = 0;
   // API-agnostic pass hash (D3D12 64-bit PSO hash, or 0 to match any PSO/object with `hash`)
   uint64_t pipeline_hash = 0;
   ShaderStage stage = ShaderStage::Pixel;
   uint32_t slot = 0;
   // The target instance: the n-th call of the pass in GPU submission order (D3D12) or draw-hook order (D3D11)
   uint32_t instance = 0;
   uint32_t space = 0;
   std::string luma_name;

   bool operator==(const Target&) const = default;
};

struct Reading
{
   uint64_t frame = 0; // Of the tracking, counted from when it started
   std::string buffer; // The buffer's address
   uint32_t first_constant = 0; // The D3D11.1 range, 0 when the whole buffer is bound
   uint32_t constant_count = 0;
   bool deferred = false; // Copied on a deferred context: the contents are those of the last execution read
   std::vector<std::byte> contents; // The bound range
   // Per 4 bytes of `contents`: the frame they last changed, 0 if never seen changing
   std::vector<uint64_t> changed;
   uint32_t calls = 0; // The shader's calls seen in the last frame
   // The last frame didn't read the slot (the call didn't happen, or its deferred command list wasn't executed yet): these are older
   bool stale = false;
};

// Presenting thread (the overlay): tracks `target` from the next frame, or nothing
void SetTarget(std::optional<Target> target);
std::optional<Target> GetTarget();
// Any thread, on the draw path
bool IsActive();

uint32_t CountCall();
// Advances the submission-order call counter by `count` and returns the starting index
uint32_t AdvanceCalls(uint32_t count);
// Incremented whenever SetTarget changes the active target, so stale command-list candidates are ignored
uint64_t GetGeneration();

struct MatchedCall
{
   Target target;
   const Shaders::Database::Shader* shader = nullptr;
};

// Matches pass identity without advancing `calls` (for D3D12 command lists resolved in ExecuteCommandLists submission order)
std::optional<MatchedCall> MatchPass(std::span<const Shaders::Database::Shader* const> shaders, Shaders::StageSet stages, uint64_t pipeline_hash = 0);
std::optional<MatchedCall> MatchCall(std::span<const Shaders::Database::Shader* const> shaders, Shaders::StageSet stages, uint64_t pipeline_hash = 0);
// Presenting thread, before the overlay draws: the contents read back for this frame, or none if the call didn't happen
void SetReading(std::optional<Reading> reading, const Target* recorded_target = nullptr);
// The last reading, empty before the first
std::optional<Reading> GetReading();
// Presents since the tracking started, whether they read the slot or not
uint64_t GetFrame();
} // namespace Track
} // namespace Trace
} // namespace Luma
#endif
