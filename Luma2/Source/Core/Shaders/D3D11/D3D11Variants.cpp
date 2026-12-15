#include "Shaders/D3D11/D3D11Variants.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "Draw/DrawModule.hpp"
#include "Hooks/D3D11/D3D11Stages.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D11/D3D11Database.hpp"
#include "Shaders/D3D11/D3D11Shaders.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Utils/Debug.hpp"
#include "Utils/Hash.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace D3D11 {
namespace {
constexpr uint16_t NO_SOURCE = 0xF;

std::atomic<uint32_t> stream_output_variants = 0;

struct Variant
{
   const Database::Shader* shader;
   // An object of the hash was made with stream output, which a replacement can't have
   bool stream_output = false;
   // The linkage of the game's object the variant was made for (held: released with the device by ReleaseVariants)
   Microsoft::WRL::ComPtr<ID3D11ClassLinkage> linkage;
   std::array<Shaders::D3D11::Published, SOURCE_COUNT> published;
   // The sources with a compiled shader, highest priority first, 4 bits each and NO_SOURCE after the last: read at bind
   std::atomic<uint16_t> order = NO_SOURCE;

   explicit Variant(const Database::Shader* shader) : shader(shader) {}
};

// In the device's private data, so its memory outlives every game object pointing into it. Its objects hold the device:
// they're released when the game releases it (ReleaseVariants), which breaks the cycle.
struct Store
{
   std::shared_ptr<Shaders::Store> shaders;
   // Lock order: before Variants' publication lock (GetCompiledShader)
   std::mutex mutex;
   std::unordered_map<uint32_t, std::unique_ptr<Variant>> variants;
   Shaders::D3D11::Retired retired;
   uint64_t generation = 0; // Of the publication applied
   bool released = false;
};

struct Binding
{
   Variant* variant;
   bool stream_output; // Made with stream output: never replaced
};

// Caller holds store.mutex.
void PublishVariant(ID3D11Device* device, Store& store, Variant& variant)
{
   const uint32_t hash = variant.shader->hash;
   for (size_t index = 0; index < SOURCE_COUNT; index++)
   {
      const Source source = Source(index);
      std::shared_ptr<const CompiledShader> compiled = GetCompiledShader(*store.shaders, hash, source);
      if (compiled && variant.stream_output)
      {
         stream_output_variants++;
         LUMA_UNIMPLEMENTED("Shaders::Variants of geometry shaders created with stream output");
      }
      Shaders::D3D11::Published& published = variant.published[index];
      const bool had_object = published.live != nullptr;
      if (!Shaders::D3D11::Publish(device, variant.shader->stage, published, std::move(compiled), store.retired, variant.linkage.Get()))
         Log::Error("Shaders: the device refused the {} variant of 0x{:08X}", GetName(source), hash);
      else if (had_object != (published.live != nullptr))
         Log::Verbose("Shaders: 0x{:08X} {} its {} variant", hash, had_object ? "no longer has" : "has", GetName(source));
   }
   uint16_t order = NO_SOURCE;
   uint32_t shift = 0;
   for (const Variants::Variant& published : GetVariants(*store.shaders, hash))
   {
      if (!published.compiled)
         continue;
      order = uint16_t((order & ~(0xFu << shift)) | (uint32_t(published.source) << shift) | (NO_SOURCE << (shift + 4)));
      shift += 4;
   }
   variant.order.store(order, std::memory_order_release);
}

// The variant a bind takes: the forced one (trace), else the highest-priority one the device has an object for. Null for the
// game's shader.
const Shaders::D3D11::Live* Choose(const Variant& variant, Choice forced, Source& source)
{
   if (forced == Choice::Original)
      return nullptr;
   if (forced != Choice::Auto)
   {
      source = Source(uint8_t(forced) - uint8_t(Choice::File));
      return variant.published[size_t(source)].current.load(std::memory_order_acquire);
   }
   for (uint16_t order = variant.order.load(std::memory_order_acquire); (order & 0xF) != NO_SOURCE; order >>= 4)
   {
      source = Source(order & 0xF);
      if (const Shaders::D3D11::Live* live = variant.published[size_t(source)].current.load(std::memory_order_acquire))
         return live;
   }
   return nullptr;
}

// Caller holds store.mutex.
Variant& FindOrCreate(ID3D11Device* device, Store& store, const Database::Shader& shader, ID3D11ClassLinkage* linkage, bool& created)
{
   std::unique_ptr<Variant>& variant = store.variants[shader.hash];
   created = !variant;
   if (created)
   {
      variant = std::make_unique<Variant>(&shader);
      variant->linkage = linkage;
      PublishVariant(device, store, *variant);
   }
   return *variant;
}
} // namespace

void CreateVariantStore(ID3D11Device* device)
{
   std::shared_ptr<Shaders::Store> shaders = GetStore(device);
   if (!shaders)
      return;
   if (Store* store = Hooks::Lifetime::SetState<Store>(device))
      store->shaders = std::move(shaders);
}

void CreateVariant(ID3D11Device* device, const Database::Shader& shader, ID3D11ClassLinkage* linkage)
{
   Store* store = Hooks::Lifetime::GetState<Store>(device);
   if (!store)
      return;
   std::scoped_lock lock(store->mutex);
   bool created = false;
   if (!store->released)
      FindOrCreate(device, *store, shader, linkage, created);
}

void AttachVariant(ID3D11Device* device, ID3D11DeviceChild* object, bool stream_output)
{
   const Database::Shader* shader = Database::D3D11::FindShader(object);
   Store* store = Hooks::Lifetime::GetState<Store>(device);
   if (!shader || !store)
      return;
   std::scoped_lock lock(store->mutex);
   if (store->released)
      return;
   bool created = false;
   Variant* variant = &FindOrCreate(device, *store, *shader, nullptr, created);
   if (stream_output && !variant->stream_output)
   {
      variant->stream_output = true;
      if (!created && std::ranges::any_of(variant->published, [](const Shaders::D3D11::Published& published) { return published.compiled != nullptr; }))
      {
         stream_output_variants++;
         LUMA_UNIMPLEMENTED("Shaders::Variants of geometry shaders created with stream output");
      }
   }
   Hooks::Lifetime::SetState<Binding>(object, variant, stream_output);
}

void SwapInVariant(ID3D11DeviceContext* context, ShaderStage stage, ID3D11DeviceChild*& shader)
{
   // Tracked whether Luma is on or not: draw callbacks and trace find the game's shaders by it
   const Binding* binding = shader ? Hooks::Lifetime::GetState<Binding>(shader) : nullptr;
   const Database::Shader* game_shader = binding ? binding->variant->shader : nullptr;
   const Shaders::D3D11::Live* replacement = nullptr;
   Source source = Source::File;
   if (binding && !binding->stream_output && Settings::IsEnabled() && IsLoaded())
   {
#if DEVELOPMENT
      const Choice forced = game_shader->forced_variant.load(std::memory_order_relaxed);
#else
      constexpr Choice forced = Choice::Auto;
#endif
      replacement = Choose(*binding->variant, forced, source);
   }
#if DEVELOPMENT
   // Per-shader Draw Purple debug override (PS and CS): substitutes Luma's magenta debug shader
   if (game_shader && game_shader->draw_purple.load(std::memory_order_relaxed) && (stage == ShaderStage::Pixel || stage == ShaderStage::Compute))
   {
      Microsoft::WRL::ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      const uint64_t purple_hash = stage == ShaderStage::Pixel ? "Luma_DrawPurple_PS"_h : "Luma_DrawPurple_CS"_h;
      if (const Shaders::D3D11::Live* purple = Resources::Database::D3D11::GetShader(device.Get(), purple_hash))
         replacement = purple;
   }
#endif
   if (BoundShaders* state = Hooks::Lifetime::GetOrCreateStateCached<BoundShaders>(context))
   {
      state->shaders[size_t(stage)] = game_shader;
      state->game_shaders[size_t(stage)] = shader;
      state->originals[size_t(stage)] = replacement ? shader : nullptr;
      state->compiled[size_t(stage)] = replacement ? replacement->compiled : nullptr;
      state->sources[size_t(stage)] = source;
      state->variant_stages.Set(stage, replacement != nullptr);
      state->callback_stages.Set(stage, game_shader && game_shader->draw_callback);
   }
   if (replacement)
      shader = replacement->object.Get();
}

void ForgetBoundShaders(ID3D11DeviceContext* context)
{
   if (BoundShaders* state = Hooks::Lifetime::GetOrCreateStateCached<BoundShaders>(context))
      *state = {};
}

const BoundShaders* GetBoundShaders(ID3D11DeviceContext* context)
{
   return Hooks::Lifetime::GetOrCreateStateCached<BoundShaders>(context);
}

StageSet BindPatchResources(ID3D11DeviceContext* context, StageSet stages)
{
   const BoundShaders* bound = GetBoundShaders(context);
   if (!bound || !(bound->variant_stages & stages).Any())
      return {};
   StageSet fulfilled;
   for (uint32_t index = 0; index < bound->compiled.size(); index++)
   {
      const ShaderStage stage = ShaderStage(index);
      const CompiledShader* compiled = bound->compiled[index].get();
      if (!(bound->variant_stages & stages).Has(stage) || bound->sources[index] != Source::Patch || !compiled)
         continue;
      const auto bound_resources = Resources::Database::D3D11::BindPatchRequests(context, stage, *compiled);
      if (!bound_resources)
         UseOriginal(context, stage);
      else if (*bound_resources)
         fulfilled.Set(stage);
   }
   return fulfilled;
}

StageSet BindRequestedResources(ID3D11DeviceContext* context, StageSet stages)
{
   const BoundShaders* bound = GetBoundShaders(context);
   if (!bound || !(bound->variant_stages & stages).Any())
      return {};
   StageSet fulfilled;
   for (uint32_t index = 0; index < bound->compiled.size(); index++)
   {
      const ShaderStage stage = ShaderStage(index);
      if ((bound->variant_stages & stages).Has(stage) && bound->compiled[index] &&
         Resources::Database::D3D11::BindRequested(context, stage, *bound->compiled[index], {}))
         fulfilled.Set(stage);
   }
   return fulfilled;
}

void PublishVariants(ID3D11Device* device)
{
   Store* store = Hooks::Lifetime::GetState<Store>(device);
   if (!store)
      return;
   std::scoped_lock lock(store->mutex);
   if (store->released)
      return;
   Shaders::D3D11::ReleaseRetired(store->retired);
   const uint64_t generation = GetGeneration(*store->shaders);
   if (store->generation == generation)
      return;
   store->generation = generation;
   for (const auto& [hash, variant] : store->variants)
      PublishVariant(device, *store, *variant);
}

uint32_t GetStreamOutputVariants()
{
   return stream_output_variants.load();
}

void ReleaseVariants(ID3D11Device* device)
{
   Store* store = Hooks::Lifetime::GetState<Store>(device);
   if (!store)
      return;
   std::scoped_lock lock(store->mutex);
   for (const auto& [hash, variant] : store->variants)
   {
      for (Shaders::D3D11::Published& published : variant->published)
         Shaders::D3D11::Release(published);
      variant->linkage.Reset();
      variant->order.store(NO_SOURCE, std::memory_order_release);
   }
   store->retired.lives.clear();
   store->shaders.reset();
   store->released = true;
}
} // namespace D3D11

void UseOriginal(ID3D11DeviceContext* context, ShaderStage stage)
{
   D3D11::BoundShaders* state = Hooks::Lifetime::GetOrCreateStateCached<D3D11::BoundShaders>(context);
   if (!state || !state->variant_stages.Has(stage))
      return;
   Hooks::Scope::Guard scope;
   ID3D11DeviceChild* shader = state->originals[size_t(stage)].Get();
   if (Draw::GetRecorded().preserve_class_instances)
   {
      Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() {
         using Traits = Hooks::D3D11::StageTraits<Stage>;
         ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES] = {};
         UINT count = D3D11_SHADER_MAX_INTERFACES;
         // WARP requires a shader output even when only the class instances are needed.
         Microsoft::WRL::ComPtr<typename Traits::Shader> previous;
         (context->*Traits::GetShader)(&previous, instances, &count);
         (context->*Traits::SetShader)(static_cast<typename Traits::Shader*>(shader), instances, count);
         for (UINT i = 0; i < count; ++i)
            if (instances[i])
               instances[i]->Release();
      });
   }
   else
      Shaders::D3D11::Bind(context, stage, shader);
   state->originals[size_t(stage)].Reset();
   state->compiled[size_t(stage)] = nullptr;
   state->variant_stages.Remove(stage);
}
} // namespace Variants
} // namespace Shaders
} // namespace Luma
