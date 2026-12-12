#include "Resources/D3D11/D3D11Samplers.hpp"

#include <algorithm>
#include <atomic>
#include <optional>
#include <mutex>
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

   SamplerState(ID3D11SamplerState* sampler_, ID3D11Device* device_, Registry* registry_, const D3D11_SAMPLER_DESC& desc_)
       : sampler(sampler_), device(device_), registry(registry_), desc(desc_)
   {
      std::scoped_lock lock(registry->mutex);
      registry->samplers.push_back(this);
   }

   ~SamplerState()
   {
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

void SwapSamplers(ID3D11SamplerState** samplers, UINT count)
{
   if (!samplers)
      return;
   for (UINT i = 0; i < count; i++)
   {
      const SamplerState* state = samplers[i] ? Hooks::Lifetime::GetState<SamplerState>(samplers[i]) : nullptr;
      if (ID3D11SamplerState* mirror = state ? state->current.load(std::memory_order_acquire) : nullptr)
         samplers[i] = mirror;
   }
}
} // namespace D3D11
} // namespace Samplers
} // namespace Resources
} // namespace Luma
