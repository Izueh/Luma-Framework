#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Shaders/Shaders.hpp"

namespace Luma {
namespace Shaders {

struct Store;

namespace Database {

struct Shader;
}

namespace Patching {

// The env variable a recipe takes Luma's space from (DXP's docs/sm51_upgrade.md)
inline constexpr std::string_view LUMA_SPACE = "LUMA_SPACE";
// Host-set env flags: true when an earlier recipe of the chain declared the cbuffer, so the next ones don't add it again
inline constexpr std::pair<std::string_view, std::string_view> ADDED_CBUFFERS[] = {{"LUMA_DATA_ADDED", "LumaData"}, {"LUMA_SETTINGS_ADDED", "LumaSettings"}};

// For the dev tools and MCP. Any thread.
struct EnvValue
{
   std::string name;
   std::string label;
   std::string key; // Its setting
   std::string default_value; // The recipe's, as text
   std::string value;
};

struct RecipeInfo
{
   std::string identity; // Relative to Recipes, prefixed with "Global/" for shared recipes
   std::filesystem::path path;
   std::string name;
   std::string description;
   std::string shader_model; // "SM5" or "SM6"
   std::string stage; // Its stage folder, empty for any stage
   std::string key; // Its switch's setting
   Mode mode = Mode::Async;
   bool enabled = false;
   bool registered = false; // It has a `meta:` name (otherwise it's shown in Development builds only)
   std::string error; // Didn't parse, or the file is gone since boot
   uint32_t matched = 0; // Shaders it changed
   std::vector<EnvValue> env;
};

struct BindingInfo
{
   std::string handle;
   std::string kind; // "texture", "cbuffer"...
   uint32_t slot = 0;
   uint32_t space = 0;
   bool resolved = false; // A Resources::Database entry of that name and kind
};

enum class ProbeBindingClass : uint8_t
{
   Unknown,
   Temp,
   Input,
   Output,
   Texture,
   TextureUav,
   RawResource,
   StructuredResource,
   CBuffer,
   Sampler,
   Uav,
};

struct ProbeResource
{
   std::string name; // export_as key
   std::string handle;
   ProbeBindingClass binding_class = ProbeBindingClass::Unknown;
   uint32_t slot = 0;
   uint32_t space = 0;
   uint8_t accessed_components = 0;
   std::optional<uint8_t> dimension;
   std::optional<uint8_t> return_type;
   std::optional<uint32_t> structure_stride;
   std::optional<uint8_t> semantic;
   std::optional<uint8_t> interpolation;
};

struct ProbeImmediate
{
   std::string name; // export_as key
   std::vector<uint64_t> raw_values;
   uint8_t type = 0; // dxp::ComponentType
};

struct ProbeMatch
{
   std::string recipe; // Recipe identity, e.g. "SM5/CS/UE_DetectTSR.recipe.yml"
   std::vector<ProbeResource> resources;
   std::vector<ProbeImmediate> immediates;

   const ProbeResource* FindResource(std::string_view name) const
   {
      for (const ProbeResource& resource : resources)
      {
         if (resource.name == name)
            return &resource;
      }
      return nullptr;
   }

   const ProbeImmediate* FindImmediate(std::string_view name) const
   {
      for (const ProbeImmediate& immediate : immediates)
      {
         if (immediate.name == name)
            return &immediate;
      }
      return nullptr;
   }
};

using ProbeObserver = void (*)(Store& store, uint32_t hash, ShaderStage stage, std::span<const ProbeMatch> probes);

struct PatchInfo
{
   uint32_t hash = 0;
   ShaderStage stage = ShaderStage::Pixel;
   bool patched = false; // Its variant is published
   bool callback = false; // The game's bytecode patch, not recipes
   bool cached = false; // From the cache
   std::vector<std::string> recipes; // The ones that changed it, in chain order
   std::vector<BindingInfo> bindings;
   std::vector<ProbeMatch> probes; // Probe-only recipes (rewrite_mode: none) that exported data
   std::string error; // Why it isn't used
   std::string report; // The recipes' step results, for this shader (Development builds, not when cached)
};

// A device's patches (Shaders::Store). Each lock is never held with another.
struct State
{
   mutable std::mutex shaders_mutex;
   std::vector<const Database::Shader*> created;
   // A nonempty id owns the immediate patch until its variant is ready. Entries are never erased.
   std::unordered_map<uint32_t, std::thread::id> creators;
   std::condition_variable published;
   std::vector<const Database::Shader*> pending;
   std::atomic<bool> running = false;
   // Set on any thread by recipe setting changes, consumed on the presenting thread
   uint64_t revision = 0; // Under shaders_mutex, also counts changes during a creation call
   std::atomic<bool> patch_all = false;

   mutable std::mutex patches_mutex;
   std::map<uint32_t, PatchInfo> patches;
   // Patched in their creation call (Options::patch_sync): a job doesn't touch them, the game's bytecode patch wins
   std::unordered_set<uint32_t> sync_patched;
   std::atomic<uint64_t> generation = 0;
};

struct Status
{
   bool needed = false;
   bool loaded = true;
   bool running = false;
   uint32_t recipes = 0;
   uint32_t shaders = 0; // Considered so far
   uint32_t patched = 0;
   uint32_t unmatched = 0;
   uint32_t failed = 0; // Matched, but unusable (a missing resource, D3D12 bindings) or the recipe failed
   uint32_t pending = 0; // Created since the last job
   uint32_t broken_recipes = 0; // Didn't parse: their shaders run as the game made them
   uint64_t generation = 0; // Moves with each finished job
};

// Init only (Game::SetOptions)
void SetOptions(const Options& options);
void SetEnginePatcher(ContainerPatcher patcher);
const Options& GetOptions();

// After the game's Init and the roots, before the settings load: reads the recipes and registers their settings
void Register();
bool IsSupported();
bool IsNeeded();

// Any thread, at each of the device's shader creations (Database::Track), once per hash: the sync callback and sync recipes run now, the rest at
// the next present's job
void TrackShader(Store& store, const Database::Shader& shader);
// Presenting thread: queues each device's patch job for the shaders it created since, or for all of them after a change
void PublishCompleted();
// Presenting thread: the recipes read again from disk, new settings registered, and
// every device's shaders patched again
void Reload();
// Presenting thread: unloaded, every patch variant goes and new shaders aren't patched; loading patches everything again
void SetLoaded(bool loaded);
bool IsLoaded();

// Null store reports recipes alone, before a device exists.
Status GetStatus(const Store* store);
std::vector<RecipeInfo> GetRecipes(const Store* store);
std::vector<PatchInfo> GetPatches(const Store& store);
std::optional<PatchInfo> FindPatch(const Store& store, uint32_t hash);
// Probe-only recipe exports (rewrite_mode: none). Observer is invoked outside patching locks on match/change/removal.
void AddProbeObserver(ProbeObserver observer);
std::vector<ProbeMatch> FindProbes(const Store& store, uint32_t hash);
std::vector<std::pair<uint32_t, std::vector<ProbeMatch>>> GetAllProbes(const Store& store);
} // namespace Patching
} // namespace Shaders
} // namespace Luma
