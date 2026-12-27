#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <mutex>
#include <shared_mutex>

#include "Game/GameRegistry.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma {
namespace Resources {
namespace Chains {
namespace {

Options options;
std::shared_mutex seeds_mutex;
std::unordered_map<uint32_t, std::vector<Seed>> seeds_by_hash;
std::atomic<uint8_t> active_mode = uint8_t(Mode::None);
std::atomic<uint8_t> frame_seed_mode = uint8_t(Mode::None);
std::atomic<bool> has_indirect_seed = false;
std::atomic<uint32_t> direct_propagations = 0;
std::atomic<uint32_t> indirect_propagations = 0;
std::atomic<int32_t> deferred_queued = 0;

constexpr std::array<std::string_view, 3> MODE_LABELS = {"Off", "Direct", "Direct & Indirect"};

const std::array SETTINGS = {
   Settings::Setting{
      .key = Resources::Keys::CHAINS.key,
      .label = "Upgrade Chains",
      .tooltip = "Propagates texture mirrors across copies (Direct) or also across draws and dispatches reading a mirror (Direct & Indirect).",
      .section = Settings::Section::Resources,
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = MODE_LABELS,
      .is_visible = [] { return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12}) && IsNeeded(); },
   },
};

void MergeSlots(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src)
{
   for (uint8_t slot : src)
   {
      if (std::ranges::find(dst, slot) == dst.end())
         dst.push_back(slot);
   }
}
} // namespace

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::AddChangeListener([](const Settings::Setting& setting, const Settings::Value& value) {
      if (setting.key == Resources::Keys::CHAINS.key)
         active_mode.store(uint8_t(std::clamp(std::get<int32_t>(value), 0, 2)), std::memory_order_relaxed);
   });
}

void SetOptions(const Options& value)
{
   std::unique_lock lock(seeds_mutex);
   options = value;
   seeds_by_hash.clear();
   bool any_indirect = false;
   for (const auto& [hash, seed] : options.seeds)
   {
      if (seed.mode >= Mode::DirectAndIndirect)
         any_indirect = true;
      seeds_by_hash[hash].push_back(seed);
   }
   active_mode.store(uint8_t(options.mode), std::memory_order_relaxed);
   frame_seed_mode.store(uint8_t(Mode::None), std::memory_order_relaxed);
   has_indirect_seed.store(any_indirect, std::memory_order_relaxed);
   Settings::SetDefault(Resources::Keys::CHAINS, int32_t(options.mode));
}

const Options& GetOptions()
{
   return options;
}

Mode GetMode()
{
   return Mode(active_mode.load(std::memory_order_relaxed));
}

Mode GetEffectiveMode()
{
   const Mode base = GetMode();
   if (base == Mode::None)
      return Mode::None;
   const Mode override_mode = Mode(frame_seed_mode.load(std::memory_order_relaxed));
   return std::max(base, override_mode);
}

bool IsNeeded()
{
   std::shared_lock lock(seeds_mutex);
   return options.mode != Mode::None || options.dynamic_seeds || !seeds_by_hash.empty();
}

bool TracksIndirect()
{
   const Mode base = GetMode();
   if (base == Mode::None)
      return false;
   return base >= Mode::DirectAndIndirect || options.dynamic_seeds || has_indirect_seed.load(std::memory_order_relaxed);
}

bool IsIndirectActive()
{
   return GetEffectiveMode() >= Mode::DirectAndIndirect;
}

void OnSeedTriggered(Mode seed_mode)
{
   const uint8_t target = uint8_t(seed_mode);
   uint8_t current = frame_seed_mode.load(std::memory_order_relaxed);
   while (target > current && !frame_seed_mode.compare_exchange_weak(current, target, std::memory_order_relaxed))
   {
   }
}

void OnPresent()
{
   frame_seed_mode.store(uint8_t(Mode::None), std::memory_order_relaxed);
}

void AddSeed(uint32_t shader_hash, Seed seed)
{
   if (shader_hash == 0)
      return;
   if (seed.mode >= Mode::DirectAndIndirect)
      has_indirect_seed.store(true, std::memory_order_relaxed);
   std::unique_lock lock(seeds_mutex);
   auto& list = seeds_by_hash[shader_hash];
   // Merge directly when an entry has the same enabled gate (including both unconditional)
   for (Seed& existing : list)
   {
      if (existing.enabled == seed.enabled)
      {
         MergeSlots(existing.rtv_slots, seed.rtv_slots);
         MergeSlots(existing.uav_slots, seed.uav_slots);
         existing.scale |= seed.scale;
         existing.mode = std::max(existing.mode, seed.mode);
         return;
      }
   }
   list.push_back(std::move(seed));
}

std::optional<Seed> FindSeed(uint32_t shader_hash)
{
   std::shared_lock lock(seeds_mutex);
   const auto it = seeds_by_hash.find(shader_hash);
   if (it == seeds_by_hash.end())
      return std::nullopt;
   const auto& list = it->second;
   if (list.size() == 1)
   {
      const Seed& single = list.front();
      if (single.enabled && !single.enabled())
         return std::nullopt;
      return single;
   }
   std::optional<Seed> merged;
   for (const Seed& entry : list)
   {
      if (entry.enabled && !entry.enabled())
         continue;
      if (!merged)
      {
         merged = entry;
         merged->enabled = nullptr;
      }
      else
      {
         MergeSlots(merged->rtv_slots, entry.rtv_slots);
         MergeSlots(merged->uav_slots, entry.uav_slots);
         merged->scale |= entry.scale;
         merged->mode = std::max(merged->mode, entry.mode);
      }
   }
   return merged;
}

bool HasScaleSeeds()
{
   std::shared_lock lock(seeds_mutex);
   for (const auto& [hash, list] : seeds_by_hash)
   {
      if (std::ranges::any_of(list, [](const Seed& seed) { return seed.scale; }))
         return true;
   }
   return false;
}

bool CanPropagate(const Upgrade::TextureInfo& source, const Upgrade::TextureInfo& target, uint32_t aspect_ratio_pixel_threshold)
{
   if (target.dimension != Upgrade::Dimension::Texture2D || !target.gpu_only)
      return false;
   if (Utils::Format::DXGI::AreCopyCompatible(source.format, target.format))
      return false;
   if (Utils::Format::DXGI::IsInteger(target.format))
      return false;
   if (Utils::Format::DXGI::IsRgba(source.format, true) != Utils::Format::DXGI::IsRgba(target.format, true))
      return false;
   if (source.width == 0 || source.height == 0 || target.width == 0 || target.height == 0)
      return false;
   if (source.width == target.width && source.height == target.height && source.depth_or_layers == target.depth_or_layers)
      return true;
   if (source.dimension != Upgrade::Dimension::Texture2D || target.depth_or_layers != 1 || target.cube || (target.width == 1 && target.height == 1))
      return false;
   const float width = float(target.width);
   const float height = float(target.height);
   const float base_threshold = float(aspect_ratio_pixel_threshold);
   const float threshold = aspect_ratio_pixel_threshold > 0 ? std::max(base_threshold, std::min(16.f, std::min(width, height) * 0.02f)) : 0.f;
   const float min_ratio = target.width <= target.height ? (width - threshold) / height : width / (height + threshold);
   const float max_ratio = target.width <= target.height ? (width + threshold) / height : width / (height - threshold);
   const float source_ratio = float(source.width) / float(source.height);
   return source_ratio >= min_ratio - FLT_EPSILON && source_ratio <= max_ratio + FLT_EPSILON;
}

DXGI_FORMAT GetPropagatedFormat(DXGI_FORMAT source, DXGI_FORMAT target)
{
   using namespace Utils::Format::DXGI;
   const auto is_wide_float = [](DXGI_FORMAT format) { return GetEncoding(format) == Encoding::SFloat && GetBitsPerPixel(format) >= 64; };
   if (is_wide_float(target) && (!is_wide_float(source) || GetBitsPerPixel(target) >= GetBitsPerPixel(source)))
      return target;
   // No alpha and no negative values
   return source == DXGI_FORMAT_R11G11B10_FLOAT ? DXGI_FORMAT_R16G16B16A16_FLOAT : source;
}

std::string_view GetModeName(Mode mode)
{
   switch (mode)
   {
   case Mode::Direct: return "Direct";
   case Mode::DirectAndIndirect: return "Direct & Indirect";
   default: return "Off";
   }
}

std::string_view GetOriginName(OriginKind kind)
{
   switch (kind)
   {
   case OriginKind::Rule: return "Rule";
   case OriginKind::CustomDimensions: return "CustomDim";
   case OriginKind::Seed: return "Seed";
   case OriginKind::DirectChain: return "DirectChain";
   case OriginKind::IndirectChain: return "IndirectChain";
   default: return "Unknown";
   }
}

Hooks::D3D11::Functions GetD3D11Functions()
{
   using enum Hooks::D3D11::Function;
   Hooks::D3D11::Functions functions;
   if (!IsNeeded())
      return functions;
   if (options.mode >= Mode::DirectAndIndirect || options.dynamic_seeds || !options.seeds.empty())
   {
      for (const Hooks::D3D11::Function function : {CreatePixelShader, CreateComputeShader, PSSetShader, CSSetShader, Draw, DrawInstanced, DrawIndexed,
              DrawIndexedInstanced, DrawAuto, DrawInstancedIndirect, DrawIndexedInstancedIndirect, Dispatch, DispatchIndirect, ClearState, FinishCommandList,
              ExecuteCommandList})
         functions.set(size_t(function));
   }
   return functions;
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   if (!IsNeeded())
      return functions;
   if (options.mode >= Mode::DirectAndIndirect || options.dynamic_seeds || !options.seeds.empty())
   {
      for (const Hooks::D3D12::Function function : {CreatePipelineState, SetPipelineState, SetRootSignature, SetRootArguments, ReleaseResource, Draw, Dispatch,
              ExecuteIndirect, Reset, ClearState, ResourceBarrier})
         functions.set(size_t(function));
   }
   return functions;
}

void CountDirectPropagation()
{
   direct_propagations.fetch_add(1, std::memory_order_relaxed);
}

void CountIndirectPropagation()
{
   indirect_propagations.fetch_add(1, std::memory_order_relaxed);
}

void CountDeferredQueued(int32_t delta)
{
   deferred_queued.fetch_add(delta, std::memory_order_relaxed);
}

Stats GetStats()
{
   uint32_t seed_count = 0;
   {
      std::shared_lock lock(seeds_mutex);
      seed_count = uint32_t(seeds_by_hash.size());
   }
   return {
      .mode = GetMode(),
      .seeds = seed_count,
      .direct_propagations = direct_propagations.load(std::memory_order_relaxed),
      .indirect_propagations = indirect_propagations.load(std::memory_order_relaxed),
      .deferred_queued = uint32_t(std::max<int32_t>(deferred_queued.load(std::memory_order_relaxed), 0)),
   };
}
} // namespace Chains
} // namespace Resources
} // namespace Luma
