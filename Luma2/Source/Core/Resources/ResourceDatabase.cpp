#include "Resources/ResourceDatabase.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <shared_mutex>

#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Utils/Debug.hpp"
#include "Log/Log.hpp"
#include "Utils/Overloaded.hpp"

namespace Luma {
namespace Resources {
namespace Database {
namespace {

// Late shader registration only appends. References into the deque remain valid.
std::shared_mutex entries_mutex;
std::deque<Entry> entries;
} // namespace

void RegisterRuntimeDefaults()
{
   // Each texture is also made again when its size or format changes. What follows the output: a swapchain resize. What follows the
   // render resolution: either.
   constexpr Invalidation OUTPUT_SIZED = Invalidation::SwapchainResize;
   constexpr Invalidation RENDER_SIZED = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange;

   struct DefaultEntry
   {
      uint64_t hash;
      std::string_view name;
      Invalidation invalidation;
   };

   constexpr std::array DEFAULTS = {
      DefaultEntry{Scene::DEPTH, "scene_depth", RENDER_SIZED},
      DefaultEntry{Scene::MOTION_VECTORS, "scene_motion_vectors", OUTPUT_SIZED},
      DefaultEntry{Sr::COLOR, "sr_color", RENDER_SIZED},
      DefaultEntry{Sr::OUTPUT, "sr_output", OUTPUT_SIZED},
      DefaultEntry{Sr::EXPOSURE, "sr_exposure", Invalidation::None},
      DefaultEntry{Sr::REACTIVE, "sr_reactive", RENDER_SIZED},
      DefaultEntry{Sr::TRANSPARENCY, "sr_transparency", RENDER_SIZED},
      DefaultEntry{Fg::HUDLESS, "fg_hudless", OUTPUT_SIZED},
      DefaultEntry{Fg::UI, "fg_ui", OUTPUT_SIZED},
   };
   for (const DefaultEntry& entry : DEFAULTS)
   {
      Register({
         .name_hash = entry.hash,
         .name = std::string(entry.name),
         .kind = Kind::RuntimeTexture,
         .owner = Owner::Core,
         .invalidation = entry.invalidation,
      });
   }
}

void SetReader(uint64_t name_hash, bool (*is_read)())
{
   if (const std::optional<uint32_t> index = Find(name_hash))
      entries[*index].is_read = is_read;
}

bool IsRead(const Entry& entry)
{
   return !entry.is_read || entry.is_read();
}

std::optional<uint32_t> RegisterRuntimeTexture(std::string_view name, Invalidation invalidation, bool stencil_view)
{
   return Register({
      .name_hash = Utils::Hash::Name(name),
      .name = std::string(name),
      .kind = Kind::RuntimeTexture,
      .owner = Owner::Game,
      .invalidation = invalidation,
      .runtime_view = stencil_view ? RuntimeView::Stencil : RuntimeView::Default,
   });
}

std::optional<uint32_t> Register(Entry entry)
{
   std::unique_lock lock(entries_mutex);
   const auto found = std::ranges::find(entries, entry.name_hash, &Entry::name_hash);
   if (found != entries.end())
   {
      Entry& registered = *found;
      if (registered.owner == Owner::Game && entry.owner == Owner::Core)
      {
         ASSERT_ONCE_MSG(false, "A game registered a Resources::Database name Core owns");
         Log::Error("Resources: the game's \"{}\" is replaced by Core's, whose entries are read-only", entry.name);
         registered = std::move(entry);
         return uint32_t(found - entries.begin());
      }
      if (registered.owner == Owner::Core && entry.owner == Owner::Game)
      {
         ASSERT_ONCE_MSG(false, "A game registered a Resources::Database name Core owns");
         Log::Error("Resources: the game's \"{}\" is refused, Core's entries are read-only", entry.name);
      }
      else
         Log::Error("Resources: a second \"{}\" is ignored", entry.name);
      return std::nullopt;
   }
   entries.push_back(std::move(entry));
   return uint32_t(entries.size() - 1);
}

std::optional<uint32_t> Find(uint64_t name_hash)
{
   std::shared_lock lock(entries_mutex);
   const auto it = std::ranges::find(entries, name_hash, &Entry::name_hash);
   return it != entries.end() ? std::optional(uint32_t(it - entries.begin())) : std::nullopt;
}

const Entry& Get(uint32_t index)
{
   std::shared_lock lock(entries_mutex);
   return entries[index];
}

std::string_view GetName(uint64_t name_hash)
{
   const std::optional<uint32_t> index = Find(name_hash);
   return index ? std::string_view(Get(*index).name) : std::string_view();
}

uint32_t GetCount()
{
   std::shared_lock lock(entries_mutex);
   return uint32_t(entries.size());
}

bool NeedsUpload(const Upload& upload, uint64_t stamp)
{
   return !upload.done || upload.stamp != stamp;
}

bool ReplaceIfChanged(Upload& upload, std::vector<std::byte>& written)
{
   if (upload.done && upload.bytes == written)
      return false;
   upload.bytes.swap(written);
   upload.done = true;
   return true;
}

void PublishShaders(Shaders::Store& store, std::vector<std::pair<uint32_t, ShaderState>> published)
{
   ShaderStates& shaders = store.luma_shaders;
   {
      std::scoped_lock lock(shaders.mutex);
      for (auto& [index, state] : published)
      {
         if (index >= shaders.by_entry.size())
            shaders.by_entry.resize(size_t(index) + 1);
         ShaderState& current = shaders.by_entry[index];
         // The same bytes as before are the same compiled shader: nothing is recreated from it
         if (current.compiled && (state.failed || (state.compiled && state.compiled->bytecode == current.compiled->bytecode)))
            state.compiled = current.compiled;
         current = std::move(state);
      }
      shaders.generation.fetch_add(1, std::memory_order_release);
   }
}

ShaderState GetShader(const Shaders::Store& store, uint32_t index)
{
   const ShaderStates& shaders = store.luma_shaders;
   std::shared_lock lock(shaders.mutex);
   return index < shaders.by_entry.size() ? shaders.by_entry[index] : ShaderState();
}

ShaderPair GetShaderPair(const Shaders::Store& store, uint32_t vertex, uint32_t pixel)
{
   const ShaderStates& shaders = store.luma_shaders;
   std::shared_lock lock(shaders.mutex);
   const auto get = [&](uint32_t index) {
      return index < shaders.by_entry.size() ? shaders.by_entry[index].compiled : nullptr;
   };
   return {get(vertex), get(pixel), shaders.generation.load(std::memory_order_relaxed)};
}

uint64_t GetGeneration(const Shaders::Store& store)
{
   return store.luma_shaders.generation.load(std::memory_order_acquire);
}

std::optional<uint64_t> GetGeneration(Device device)
{
   if (const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device))
      return GetGeneration(*store);
   return std::nullopt;
}

void Invalidate(Device device, Invalidation reason)
{
   std::visit(
      Overloaded{
         [reason](ID3D11Device* d3d11) {
            if (d3d11)
               Invalidate(d3d11, reason);
         },
         [reason](ID3D12Device* d3d12) {
            if (d3d12)
               Invalidate(d3d12, reason);
         },
         [](std::monostate) {},
         [](VkDevice_T*) {},
      },
      device);
}
} // namespace Database
} // namespace Resources
} // namespace Luma
