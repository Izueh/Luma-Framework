#include "Resources/ResourcePool.hpp"
#include "Resources/ResourceKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>

#include "Game/GameRegistry.hpp"
#include "Resources/ResourcePoolInternal.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma {
namespace Resources {
namespace Pool {
namespace {

Options g_options;
std::atomic<bool> g_options_enabled{false};
std::atomic<bool> g_active{true};
std::atomic<bool> g_hooked{false};

constexpr std::array<std::string_view, 2> RESOURCE_TABLE = {"Luma", "Resources"};
const Settings::Setting RESOURCE_POOL_DESCRIPTOR = {
   .label = "Resource Pool",
   .tooltip = "Pools staging/dynamic buffers and streaming textures and defers resource destruction off the hot path to reduce streaming hitches.",
   .section = Settings::Section::Resources,
   .visibility = Settings::Visibility::Release,
   .requires_restart = &Settings::ChangedSinceLaunch,
   .is_visible = [] { return IsSupported() && g_options_enabled.load(std::memory_order_relaxed); },
};

const std::array SETTINGS = {
   Settings::WithSchema(Keys::RESOURCE_POOL, {RESOURCE_TABLE, "Pool"}, true, RESOURCE_POOL_DESCRIPTOR),
};

void AccumulateStats(Stats& dst, const Stats& src)
{
   dst.upload_hits += src.upload_hits;
   dst.upload_misses += src.upload_misses;
   dst.readback_hits += src.readback_hits;
   dst.readback_misses += src.readback_misses;
   dst.default_hits += src.default_hits;
   dst.default_misses += src.default_misses;
   dst.texture_hits += src.texture_hits;
   dst.texture_misses += src.texture_misses;
   dst.pooled_buffers += src.pooled_buffers;
   dst.pooled_bytes += src.pooled_bytes;
   dst.retiring_buffers += src.retiring_buffers;
   dst.deferred_queued += src.deferred_queued;
   dst.deferred_drained += src.deferred_drained;
   dst.worst_drain_ms = std::max(dst.worst_drain_ms, src.worst_drain_ms);
}
} // namespace

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::AddChangeListener([](const Settings::Setting& setting, const Settings::Value& value) {
      if (setting.key == Keys::RESOURCE_POOL.key)
         g_active.store(std::get<bool>(value), std::memory_order_relaxed);
   });
}

void SetOptions(const Options& options)
{
   g_options = options;
   g_options_enabled.store(options.enabled, std::memory_order_release);
   g_active.store(options.default_active, std::memory_order_relaxed);
   Settings::SetDefault(Keys::RESOURCE_POOL, options.default_active);
}

const Options& GetOptions()
{
   return g_options;
}

bool IsSupported()
{
   return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12});
}

bool IsNeeded()
{
   return g_options_enabled.load(std::memory_order_relaxed) && g_hooked.load(std::memory_order_relaxed);
}

bool IsActive()
{
   return IsNeeded() && Settings::IsEnabled() && g_active.load(std::memory_order_relaxed);
}

Hooks::D3D11::Functions GetD3D11Functions()
{
   Hooks::D3D11::Functions functions;
   if (!g_options_enabled.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed))
      return functions;
   g_hooked.store(true, std::memory_order_release);
   functions.set(size_t(Hooks::D3D11::Function::ResourcePool));
   if (g_options.pool_upload_buffers || g_options.pool_readback_buffers || g_options.pool_default_buffers || g_options.throttle_releases)
      functions.set(size_t(Hooks::D3D11::Function::CreateBuffer));
   if (g_options.pool_streaming_textures || g_options.throttle_releases)
      functions.set(size_t(Hooks::D3D11::Function::CreateTexture2D));
   return functions;
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   Hooks::D3D12::Functions functions;
   if (!g_options_enabled.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed))
      return functions;
   g_hooked.store(true, std::memory_order_release);
   functions.set(size_t(Hooks::D3D12::Function::CreateResource));
   functions.set(size_t(Hooks::D3D12::Function::ResourcePool));
   if (g_options.pool_upload_buffers || g_options.pool_readback_buffers || g_options.pool_default_buffers || g_options.pool_streaming_textures)
   {
      functions.set(size_t(Hooks::D3D12::Function::GetResourceDesc));
      functions.set(size_t(Hooks::D3D12::Function::Copy));
   }
   if (g_options.pool_streaming_textures)
   {
      functions.set(size_t(Hooks::D3D12::Function::ResourceBarrier));
      functions.set(size_t(Hooks::D3D12::Function::Reset));
   }
   return functions;
}

Stats GetStats()
{
   Stats stats;
   stats.enabled = g_options_enabled.load(std::memory_order_relaxed);
   stats.active = IsActive();
   if (!IsNeeded())
      return stats;
   AccumulateStats(stats, D3D11::GetBackendStats());
   AccumulateStats(stats, D3D12::GetBackendStats());
   return stats;
}
} // namespace Pool
} // namespace Resources
} // namespace Luma
