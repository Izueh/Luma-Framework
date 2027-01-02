#pragma once

#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Hooks/HookFunctions.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/Resources.hpp"

namespace Luma {
namespace Resources {
namespace Chains {

enum class OriginKind : uint8_t
{
   Rule,
   CustomDimensions,
   Seed,
   DirectChain,
   IndirectChain,
};

struct Origin
{
   OriginKind kind = OriginKind::Rule;
   uint32_t shader_hash = 0;

   bool operator==(const Origin&) const = default;
};

struct Stats
{
   Mode mode = Mode::None;
   uint32_t seeds = 0;
   uint32_t direct_propagations = 0;
   uint32_t indirect_propagations = 0;
   uint32_t deferred_queued = 0;
};

void Register();
void SetOptions(const Options& options);
const Options& GetOptions();
Mode GetMode();
Mode GetEffectiveMode();
bool IsNeeded();
bool TracksIndirect();
bool IsIndirectActive();
void OnSeedTriggered(Mode seed_mode);
void OnPresent();
void AddSeed(uint32_t shader_hash, Seed seed);
std::optional<Seed> FindSeed(uint32_t shader_hash);
bool HasScaleSeeds();
bool CanPropagate(const Upgrade::TextureInfo& source, const Upgrade::TextureInfo& target, uint32_t aspect_ratio_pixel_threshold = 1);
// The mirror format of a target chained from a source mirror: the source's, but never narrower than the target (a wide float target is kept, R11G11B10 becomes RGBA16F).
DXGI_FORMAT GetPropagatedFormat(DXGI_FORMAT source, DXGI_FORMAT target);
std::string_view GetModeName(Mode mode);
std::string_view GetOriginName(OriginKind kind);
Hooks::D3D11::Functions GetD3D11Functions();
Hooks::D3D12::Functions GetD3D12Functions();
void CountDirectPropagation();
void CountIndirectPropagation();
void CountDeferredQueued(int32_t delta);
Stats GetStats();
} // namespace Chains
} // namespace Resources
} // namespace Luma
