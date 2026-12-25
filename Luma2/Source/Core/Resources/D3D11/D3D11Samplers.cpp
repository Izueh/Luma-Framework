#include "Resources/D3D11/D3D11Samplers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <optional>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Hooks/ObjectLifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Utils/Debug.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Samplers {
namespace D3D11 {
namespace {

constexpr uint32_t NO_GENERATION = UINT32_MAX;

struct SamplerState;

// Mirror substitution replaces the pointer passed to D3D11, so the context never AddRefs the game's sampler.
// Wrappers like dgVoodoo2 keep raw cached pointers expecting that binding ref, so we hold it here per stage/slot.
struct BoundSamplers
{
   std::array<std::array<ComPtr<ID3D11SamplerState>, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT>, 6> slots = {};
};

std::shared_mutex sampler_map_mutex;
std::unordered_map<ID3D11SamplerState*, SamplerState*> sampler_map;

// In the device's private data: its tracked samplers, for the present after its offset changed. Its samplers hold the device, so
// it outlives them.
struct Registry
{
   // Lock order: before a sampler's
   std::mutex mutex;
   std::vector<SamplerState*> samplers;
   // Presenting thread
   uint32_t refreshed_generation = NO_GENERATION;
};

Registry* GetRegistry(ID3D11Device* device)
{
   return Hooks::Lifetime::GetOrCreateState<Registry>(device, [] { return new Registry(); });
}

struct SamplerState
{
   ID3D11SamplerState* sampler = nullptr; // Compared only: its final release destroys this
   ID3D11Device* device = nullptr;
   Registry* registry = nullptr;
   D3D11_SAMPLER_DESC desc = {};
   // The mirror for the offset of `generation`, null when the sampler isn't upgraded. Read lock-free at every bind.
   std::atomic<ID3D11SamplerState*> current = nullptr;
   std::atomic<uint32_t> generation = NO_GENERATION;
   // Every mirror made, by offset: they keep `current` alive
   std::mutex mutex;
   std::vector<std::pair<float, ComPtr<ID3D11SamplerState>>> mirrors;

   SamplerState(ID3D11SamplerState* sampler, ID3D11Device* device, Registry* registry, const D3D11_SAMPLER_DESC& desc)
       : sampler(sampler), device(device), registry(registry), desc(desc)
   {
      {
         std::scoped_lock lock(registry->mutex);
         registry->samplers.push_back(this);
      }
      std::unique_lock lock(sampler_map_mutex);
      sampler_map[sampler] = this;
   }

   ~SamplerState()
   {
      {
         std::unique_lock lock(sampler_map_mutex);
         if (const auto it = sampler_map.find(sampler); it != sampler_map.end() && it->second == this)
            sampler_map.erase(it);
      }
      std::scoped_lock lock(registry->mutex);
      std::erase(registry->samplers, this);
   }
};

void Refresh(SamplerState& state, uint32_t generation)
{
   std::scoped_lock lock(state.mutex);
   if (state.generation.load(std::memory_order_acquire) == generation)
      return;
   const float offset = GetLodBiasOffset(state.device);
   ID3D11SamplerState* mirror = nullptr;
   const auto found = std::ranges::find(state.mirrors, offset, &std::pair<float, ComPtr<ID3D11SamplerState>>::first);
   if (found != state.mirrors.end())
      mirror = found->second.Get();
   else if (const std::optional<D3D11_SAMPLER_DESC> mirror_desc = GetMirrorDesc(state.desc, offset))
   {
      ComPtr<ID3D11SamplerState> created;
      {
         const Hooks::Scope::Guard scope;
         [[maybe_unused]] const HRESULT hr = state.device->CreateSamplerState(&*mirror_desc, &created);
         ASSERT_ONCE(SUCCEEDED(hr));
      }
      mirror = created.Get();
      // D3D11 deduplicates samplers: a mirror that is another tracked sampler is held like any other, one that is this sampler isn't
      // (its own reference would keep it alive)
      if (mirror == state.sampler)
      {
         mirror = nullptr;
         created.Reset();
      }
      state.mirrors.emplace_back(offset, std::move(created));
   }
   else
      state.mirrors.emplace_back(offset, nullptr);
   state.current.store(mirror, std::memory_order_relaxed);
   state.generation.store(generation, std::memory_order_release);
}
} // namespace

void TrackSampler(ID3D11Device* device, const D3D11_SAMPLER_DESC& desc, ID3D11SamplerState* sampler)
{
   // D3D11 gives the same object for the same desc: tracked once
   if (!sampler || Hooks::Lifetime::GetState<SamplerState>(sampler))
      return;
   Registry* registry = GetRegistry(device);
   if (!registry)
      return;
   if (SamplerState* state = Hooks::Lifetime::GetOrCreateState<SamplerState>(sampler, [&] { return new SamplerState(sampler, device, registry, desc); }))
      Refresh(*state, GetGeneration(device));
}

void RefreshMirrors(ID3D11Device* device)
{
   Registry* registry = Hooks::Lifetime::GetState<Registry>(device);
   if (!registry)
      return;
   const uint32_t generation = GetGeneration(device);
   if (std::exchange(registry->refreshed_generation, generation) == generation)
      return;
   std::scoped_lock lock(registry->mutex);
   for (SamplerState* state : registry->samplers)
      Refresh(*state, generation);
}

void SwapSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11SamplerState** samplers)
{
   if (!samplers || count == 0)
      return;
   const UINT capped = std::min<UINT>(count, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT);
   std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> swapped = {};
   bool any_swapped = false;
   {
      std::shared_lock lock(sampler_map_mutex);
      for (UINT i = 0; i < capped; i++)
      {
         if (!samplers[i])
            continue;
         const auto it = sampler_map.find(samplers[i]);
         if (it == sampler_map.end())
            continue;
         if (ID3D11SamplerState* mirror = it->second->current.load(std::memory_order_acquire))
         {
            swapped[i] = mirror;
            any_swapped = true;
         }
      }
   }
   const size_t stage_index = size_t(stage);
   BoundSamplers* bound = (context && stage_index < 6)
      ? (any_swapped ? Hooks::Lifetime::GetOrCreateState<BoundSamplers>(context, [] { return new BoundSamplers(); })
                     : Hooks::Lifetime::GetState<BoundSamplers>(context))
      : nullptr;
   for (UINT i = 0; i < capped; i++)
   {
      if (swapped[i])
      {
         if (bound && start + i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT)
            bound->slots[stage_index][start + i] = samplers[i];
         samplers[i] = swapped[i];
      }
      else if (bound && start + i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT)
         bound->slots[stage_index][start + i].Reset();
   }
}

void ForgetSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count)
{
   if (auto* bound = Hooks::Lifetime::GetState<BoundSamplers>(context))
      for (UINT i = 0; i < count; ++i)
         bound->slots[size_t(stage)][start + i].Reset();
}

void ReadSamplers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11SamplerState** samplers)
{
   if (!samplers || start >= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT || count > D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - start)
      return;
   const auto* bound = Hooks::Lifetime::GetState<BoundSamplers>(context);
   if (!bound)
      return;
   // D3D11 deduplicates samplers. Different originals can share a mirror, so use the binding slot.
   for (UINT i = 0; i < count; ++i)
   {
      ID3D11SamplerState* game = bound->slots[size_t(stage)][start + i].Get();
      if (game && samplers[i] && game != samplers[i])
      {
         game->AddRef();
         samplers[i]->Release();
         samplers[i] = game;
      }
   }
}

void ForgetContextState(ID3D11DeviceContext* context)
{
   BoundSamplers* bound = context ? Hooks::Lifetime::GetState<BoundSamplers>(context) : nullptr;
   if (!bound)
      return;
   for (auto& stage_slots : bound->slots)
      for (auto& slot : stage_slots)
         slot.Reset();
}
} // namespace D3D11
} // namespace Samplers
} // namespace Resources
} // namespace Luma
