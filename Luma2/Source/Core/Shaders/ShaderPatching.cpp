#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderKeys.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <expected>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if LUMA_USE_DXP
#include <dxp/RecipeReport.hpp>
#include <dxp/Version.hpp>
#include <dxp/sm5/Recipe.hpp>
#ifdef _WIN64
#include <dxp/sm6/Recipe.hpp>
#endif
#endif

#include "Resources/ResourceBindings.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "Shaders/ShaderCache.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderInvariants.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "System/JobQueue.hpp"
#include "System/Paths.hpp"
#include "Utils/Debug.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Json.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Shaders {
namespace Patching {

// The patch index in the cache, by patch key. Not in an anonymous namespace: glaze can't reflect types with internal linkage.
constexpr uint32_t PATCH_INDEX_VERSION = 2;

struct IndexBinding
{
   std::string handle;
   std::string kind;
   uint32_t slot = 0;
   uint32_t space = 0;
};

struct IndexProbeResource
{
   std::string name;
   std::string handle;
   uint8_t binding_class = 0;
   uint32_t slot = 0;
   uint32_t space = 0;
   uint8_t accessed_components = 0;
   std::optional<uint8_t> dimension;
   std::optional<uint8_t> return_type;
   std::optional<uint32_t> structure_stride;
   std::optional<uint8_t> semantic;
   std::optional<uint8_t> interpolation;
};

struct IndexProbeImmediate
{
   std::string name;
   std::vector<uint64_t> raw_values;
   uint8_t type = 0;
};

struct IndexProbeMatch
{
   std::string recipe;
   std::vector<IndexProbeResource> resources;
   std::vector<IndexProbeImmediate> immediates;
};

struct IndexEntry
{
   bool modified = false;
   std::vector<std::string> recipes;
   std::vector<IndexBinding> bindings;
   std::vector<IndexProbeMatch> probes;
};

struct IndexFile
{
   uint32_t version = PATCH_INDEX_VERSION;
   std::unordered_map<std::string, IndexEntry> entries;
};

namespace {

Options options;
ContainerPatcher engine_patcher = nullptr;
// Written only by Game::Init, before Register.
std::unordered_set<std::string> global_recipes;

struct RecipeOptions
{
   std::optional<bool> default_enabled;
   Mode mode = Mode::Async;
   RecipeFilter filter = nullptr;
};

std::unordered_map<std::string, RecipeOptions> recipe_options;
bool has_sync_recipes = false;
bool needed = false;
std::atomic<bool> loaded = true;
std::mutex probe_observers_mutex;
std::vector<ProbeObserver> probe_observers;

#if DEVELOPMENT || TEST
std::string GetDumpName(const Database::Shader& shader)
{
   return std::format("0x{:08X}.patched{}{}.cso", shader.hash, shader.target.empty() ? "" : ".", shader.target);
}

// The patched shader next to the game's dumps
void Dump(const Database::Shader& shader, std::span<const uint8_t> bytecode)
{
   if (!Settings::Get(Shaders::Keys::DUMP_SHADERS))
      return;
   const std::filesystem::path directory = System::Paths::GetShaderDump();
   std::error_code error;
   std::filesystem::create_directories(directory, error);
   std::ofstream stream(directory / GetDumpName(shader), std::ios::binary | std::ios::trunc);
   stream.write(reinterpret_cast<const char*>(bytecode.data()), std::streamsize(bytecode.size()));
}
#endif

// The game's bytecode patch on `shader`: its container with the new instructions, empty if the game left it as it is
std::vector<uint8_t> RunCallback(BytecodePatcher patcher, const Database::Shader& shader)
{
   const std::span<const uint8_t> code = Container::GetProgramCode(shader.bytecode);
   if (code.empty())
      return {};
   const std::optional<std::vector<uint8_t>> patched = patcher(shader.stage, shader.hash, code, shader.bytecode);
   if (!patched)
      return {};
   std::vector<uint8_t> container = Container::ReplaceProgramCode(shader.bytecode, *patched);
   if (container.empty())
      Log::Error("Shaders: the game's patch of 0x{:08X} isn't a whole number of tokens, it's ignored", shader.hash);
   return container;
}

Variants::Variant MakeVariant(uint32_t hash, std::string file, std::shared_ptr<const CompiledShader> compiled)
{
   return {.hash = hash, .source = Variants::Source::Patch, .priority = Variants::PATCH_PRIORITY, .file = std::move(file), .compiled = std::move(compiled)};
}

#if LUMA_USE_DXP
enum class ShaderModel : uint8_t
{
   Sm5,
   Sm6,
};

#ifdef _WIN64
using ParsedRecipe = std::variant<std::shared_ptr<const dxp::sm5::Recipe>, std::shared_ptr<const dxp::sm6::Recipe>>;
#else
using ParsedRecipe = std::variant<std::shared_ptr<const dxp::sm5::Recipe>>;
#endif

// Recipe settings point at these strings. Keep each recipe in the deque, including when its file is removed.
struct Recipe
{
   struct Env
   {
      std::string name;
      std::string label;
      std::string tooltip;
      std::string key;
      Settings::Visibility visibility = Settings::Visibility::Development;
      dxp::PrimitiveValue default_value = false;
   };

   std::string identity;
   std::filesystem::path path;
   ShaderModel model = ShaderModel::Sm5;
   std::optional<ShaderStage> stage;
   std::string stage_name;
   std::string name;
   std::string description;
   std::string key;
   bool registered = false;
   Settings::Visibility visibility = Settings::Visibility::Development;
   bool default_enabled = true;
   Mode mode = Mode::Async;
   std::vector<Env> env;
   // The recipe's LUMA_SPACE, typed by its default: the host's value, not a setting (Luma's space on D3D12, 0 on D3D11)
   std::optional<dxp::PrimitiveValue> luma_space;
   // Replaced by a reload under recipes_mutex.
   std::optional<ParsedRecipe> parsed;
   uint64_t content = 0; // FNV-1a of the file: a changed recipe misses the cache
   std::string error;
};

std::mutex recipes_mutex;
std::deque<Recipe> recipes;

// The index of what recipe chains did to shaders, by patch key. Lock order: never held with another lock.
std::mutex index_mutex;
std::unordered_map<std::string, IndexEntry> index;
bool index_loaded = false;
std::atomic<bool> index_dirty = false;
bool saving_index = false; // Presenting thread

// A parsed recipe and its environment as of the snapshot.
struct Link
{
   Mode mode = Mode::Async;
   std::string identity;
   ShaderModel model = ShaderModel::Sm5;
   std::optional<ShaderStage> stage;
   ParsedRecipe recipe;
   dxp::PatchOptions options;
   std::string key; // What the recipe and its environment are, for the cache key
   RecipeFilter filter = nullptr;
};

using Chain = std::vector<Link>;
// Immutable snapshots shared by creation threads and workers. Invalidated under recipes_mutex.
std::map<Api, std::shared_ptr<const Chain>> chains;

constexpr std::pair<std::string_view, ShaderStage> SM5_STAGE_FOLDERS[] = {{"VS", ShaderStage::Vertex}, {"HS", ShaderStage::Hull}, {"DS", ShaderStage::Domain},
   {"GS", ShaderStage::Geometry}, {"PS", ShaderStage::Pixel}, {"CS", ShaderStage::Compute}};
constexpr std::pair<std::string_view, ShaderStage> SM6_STAGE_FOLDERS[] = {{"VS", ShaderStage::Vertex}, {"HS", ShaderStage::Hull}, {"DS", ShaderStage::Domain},
   {"GS", ShaderStage::Geometry}, {"PS", ShaderStage::Pixel}, {"CS", ShaderStage::Compute}, {"AS", ShaderStage::Amplification}, {"MS", ShaderStage::Mesh}};

std::optional<std::string> ReadFile(const std::filesystem::path& path)
{
   std::ifstream stream(path, std::ios::binary);
   if (!stream)
      return std::nullopt;
   return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

Settings::Visibility ParseVisibility(const dxp::MetaValue* value, Settings::Visibility fallback)
{
   const std::string* text = value ? value->AsString() : nullptr;
   if (!text)
      return fallback;
   if (*text == "release")
      return Settings::Visibility::Release;
   if (*text == "test")
      return Settings::Visibility::Test;
   if (*text == "development")
      return Settings::Visibility::Development;
   Log::Warning("Shaders: unknown recipe visibility \"{}\" (release, test, development)", *text);
   return fallback;
}

std::string ToText(const dxp::PrimitiveValue& value)
{
   return std::visit(
      [](const auto& typed) -> std::string {
         if constexpr (std::is_same_v<std::decay_t<decltype(typed)>, bool>)
            return typed ? "true" : "false";
         else
            return std::format("{}", typed);
      },
      value);
}

Settings::Value ToSetting(const dxp::PrimitiveValue& value)
{
   return std::visit(
      [](const auto& typed) -> Settings::Value {
         using T = std::decay_t<decltype(typed)>;
         if constexpr (std::is_same_v<T, bool>)
            return typed;
         else if constexpr (std::is_same_v<T, double>)
            return float(typed);
         else
            return int32_t(typed);
      },
      value);
}

// The setting's value with the type of the recipe's default (DXP compares immediates by type)
dxp::PrimitiveValue FromSetting(const Settings::Value& value, const dxp::PrimitiveValue& type_of)
{
   double number = 0.0;
   if (const bool* typed = std::get_if<bool>(&value))
      number = *typed ? 1.0 : 0.0;
   else if (const int32_t* typed_int = std::get_if<int32_t>(&value))
      number = double(*typed_int);
   else if (const float* typed_float = std::get_if<float>(&value))
      number = double(*typed_float);
   return std::visit([number](const auto& typed) -> dxp::PrimitiveValue { return std::decay_t<decltype(typed)>(number); }, type_of);
}

// Parses the file into `recipe`, under recipes_mutex.
void Parse(Recipe& recipe)
{
   const std::optional<std::string> text = ReadFile(recipe.path);
   if (!text)
   {
      recipe.error = "The file is gone";
      recipe.parsed.reset();
      return;
   }
   // Before DXP runs: a crash inside it (it can't report one) then names the recipe
   Log::Info("Shaders: parsing {} recipe {}", recipe.model == ShaderModel::Sm6 ? "SM6" : "SM5", recipe.identity);
#ifdef _WIN64
   if (recipe.model == ShaderModel::Sm6)
   {
      auto parsed = dxp::sm6::Recipe::ParseFromText(*text, recipe.identity);
      if (!parsed)
      {
         recipe.error = parsed.error();
         recipe.parsed.reset();
         Log::Error("Shaders: SM6 recipe {} doesn't parse: {}", recipe.identity, recipe.error);
         return;
      }
      recipe.parsed = std::make_shared<const dxp::sm6::Recipe>(std::move(*parsed));
   }
   else
#endif
   {
      auto parsed = dxp::sm5::Recipe::ParseFromText(*text, recipe.identity);
      if (!parsed)
      {
         // Its shaders go back to the game's until it's fixed and reloaded
         recipe.error = parsed.error();
         recipe.parsed.reset();
         Log::Error("Shaders: SM5 recipe {} doesn't parse: {}", recipe.identity, recipe.error);
         return;
      }
      recipe.parsed = std::make_shared<const dxp::sm5::Recipe>(std::move(*parsed));
   }
   recipe.error.clear();
   recipe.content = Utils::Hash::Name(*text);
   recipe.luma_space.reset();
   const auto& env_map = std::visit([](const auto& r) -> const std::unordered_map<std::string, dxp::PrimitiveValue>& { return r->GetEnv(); }, *recipe.parsed);
   if (const auto it = env_map.find(std::string(LUMA_SPACE)); it != env_map.end())
      recipe.luma_space = it->second;
}

// The recipe files under Recipes/SM5 and Recipes/SM6: each model root for any stage, its stage folders for one.
void Scan(std::deque<Recipe>& found, const std::filesystem::path& root, std::string_view prefix)
{
   const auto scan_folder = [&](const std::filesystem::path& folder, ShaderModel model, std::optional<ShaderStage> stage, std::string_view stage_name) {
      std::error_code error;
      std::vector<std::filesystem::path> files;
      for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
      {
         const std::wstring name = it->path().filename().wstring();
         if (it->is_regular_file(error) && name.ends_with(L".recipe.yml"))
            files.push_back(it->path());
      }
      std::ranges::sort(files, {}, [](const std::filesystem::path& path) { return path.filename().wstring(); });
      for (const std::filesystem::path& path : files)
      {
         std::string identity(prefix);
         identity += Utils::Strings::ToUtf8(std::filesystem::path(path.lexically_relative(root).generic_wstring()));
         if (!prefix.empty() && !global_recipes.contains(identity))
            continue;
         Recipe& recipe = found.emplace_back();
         recipe.identity = std::move(identity);
         recipe.path = path;
         recipe.model = model;
         recipe.stage = stage;
         recipe.stage_name = stage_name;
      }
   };
   const auto scan_model = [&](const std::filesystem::path& model_root, ShaderModel model, std::span<const std::pair<std::string_view, ShaderStage>> stages) {
      scan_folder(model_root, model, std::nullopt, {});
      for (const auto& [name, stage] : stages)
         scan_folder(model_root / name, model, stage, name);
      std::error_code error;
      for (std::filesystem::directory_iterator it(model_root, error), end; !error && it != end; it.increment(error))
      {
         const std::string name = Utils::Strings::ToUtf8(it->path().filename());
         if (it->is_directory(error) && !std::ranges::contains(stages, name, &std::pair<std::string_view, ShaderStage>::first))
            Log::Warning("Shaders: recipe folder {}/{} isn't a valid stage, it's ignored", model == ShaderModel::Sm6 ? "SM6" : "SM5", name);
      }
   };
   scan_model(root / "SM5", ShaderModel::Sm5, SM5_STAGE_FOLDERS);
#ifdef _WIN64
   scan_model(root / "SM6", ShaderModel::Sm6, SM6_STAGE_FOLDERS);
#endif
   // Global also holds engine-specific recipes loaded directly by their consumers.
   if (!prefix.empty())
      return;
   std::error_code error;
   for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
   {
      const std::string name = Utils::Strings::ToUtf8(it->path().filename());
      if (it->is_directory(error) && name != "SM5" && name != "SM6")
         Log::Warning("Shaders: recipe folder {} must live under Recipes/SM5 or Recipes/SM6, it's ignored", name);
      else if (it->is_regular_file(error) && name.ends_with(".recipe.yml"))
         Log::Warning("Shaders: recipe {} must live under Recipes/SM5 or Recipes/SM6, it's ignored", name);
   }
}

// The recipe's own description (its `meta:`), which DXP reports without reading: name, description, default_enabled, visibility,
// env: {VAR: {label, tooltip, visibility}}
void ReadMeta(Recipe& recipe)
{
   const std::optional<dxp::MetaValue> meta = recipe.parsed ? std::visit([](const auto& r) { return r->GetMeta(); }, *recipe.parsed) : std::nullopt;
   recipe.name = recipe.identity;
   if (!meta)
      return;
   if (const dxp::MetaValue* name = meta->Find("name"); name && name->AsString())
   {
      recipe.name = *name->AsString();
      recipe.registered = true;
      recipe.visibility = Settings::Visibility::Release;
   }
   if (const dxp::MetaValue* description = meta->Find("description"); description && description->AsString())
      recipe.description = *description->AsString();
   if (const dxp::MetaValue* enabled = meta->Find("default_enabled"); enabled && enabled->AsBool())
      recipe.default_enabled = *enabled->AsBool();
   recipe.visibility = ParseVisibility(meta->Find("visibility"), recipe.visibility);
}

void RegisterSettings(Recipe& recipe, std::vector<const Settings::Setting*>& added_settings)
{
   const auto add = [&](const Settings::Setting& setting) {
      if (Settings::Register(std::span(&setting, 1), Settings::Kind::Recipe))
         added_settings.push_back(Settings::Find(setting.key));
   };
   recipe.key = "Recipes." + recipe.identity;
   add({.key = recipe.key,
      .label = recipe.name,
      .tooltip = recipe.description,
      .section = Settings::Section::Recipes,
      .visibility = recipe.visibility,
      .default_value = recipe.default_enabled,
      .source = Settings::Sources::Recipe{recipe.identity, {}}});
   const std::optional<dxp::MetaValue> meta = std::visit([](const auto& r) { return r->GetMeta(); }, *recipe.parsed);
   const dxp::MetaValue* env_meta = meta ? meta->Find("env") : nullptr;
   const auto& env_map = std::visit([](const auto& r) -> const std::unordered_map<std::string, dxp::PrimitiveValue>& { return r->GetEnv(); }, *recipe.parsed);
   std::vector<std::pair<std::string, dxp::PrimitiveValue>> env(env_map.begin(), env_map.end());
   std::ranges::sort(env, {}, &std::pair<std::string, dxp::PrimitiveValue>::first);
   for (auto& [name, value] : env)
   {
      if (name == LUMA_SPACE || std::ranges::contains(ADDED_CBUFFERS, name, &std::pair<std::string_view, std::string_view>::first))
         continue;
      Recipe::Env& variable = recipe.env.emplace_back();
      variable.name = name;
      variable.label = name;
      variable.default_value = value;
      variable.key = std::format("Recipes.{}.{}", recipe.identity, name);
      // An environment value the recipe doesn't describe is a developer's knob
      if (const dxp::MetaValue* described = env_meta ? env_meta->Find(name) : nullptr)
      {
         if (const dxp::MetaValue* label = described->Find("label"); label && label->AsString())
            variable.label = *label->AsString();
         if (const dxp::MetaValue* tooltip = described->Find("tooltip"); tooltip && tooltip->AsString())
            variable.tooltip = *tooltip->AsString();
         variable.visibility = ParseVisibility(described->Find("visibility"), recipe.visibility);
      }
      // Dev-only env knobs land in Framework -> Recipes while a release recipe's own toggle is in Settings;
      // prefix with the recipe name so the knob isn't orphaned without context.
      if (variable.visibility == Settings::Visibility::Development && recipe.visibility != Settings::Visibility::Development)
         variable.label = std::format("{}: {}", recipe.name, variable.label);
   }
   for (const Recipe::Env& variable : recipe.env)
   {
      add({.key = variable.key,
         .label = variable.label,
         .tooltip = variable.tooltip,
         .section = Settings::Section::Recipes,
         .visibility = variable.visibility,
         .default_value = ToSetting(variable.default_value),
         .source = Settings::Sources::Recipe{recipe.identity, variable.name}});
   }
}

std::vector<const Settings::Setting*> ReadRecipes()
{
   std::deque<Recipe> scanned;
   if (!global_recipes.empty())
      Scan(scanned, System::Paths::GetGlobalRecipes(), "Global/");
   Scan(scanned, System::Paths::GetRecipes(), {});
   std::vector<const Settings::Setting*> added_settings;
   std::scoped_lock lock(recipes_mutex);
   chains.clear();
   for (Recipe& recipe : recipes)
   {
      recipe.parsed.reset();
      recipe.error = "The file is gone";
   }
   for (Recipe& file : scanned)
   {
      const auto known = std::ranges::find(recipes, file.identity, &Recipe::identity);
      Recipe& recipe = known == recipes.end() ? recipes.emplace_back(std::move(file)) : *known;
      Parse(recipe);
      if (recipe.key.empty())
      {
         ReadMeta(recipe);
         if (const auto it = recipe_options.find(recipe.identity); it != recipe_options.end())
         {
            recipe.default_enabled = it->second.default_enabled.value_or(recipe.default_enabled);
            recipe.mode = it->second.mode;
         }
         if (recipe.parsed)
            RegisterSettings(recipe, added_settings);
      }
   }
   return added_settings;
}

std::shared_ptr<const Chain> MakeChain(Api api)
{
   std::scoped_lock lock(recipes_mutex);
   auto& snapshot = chains[api];
   if (snapshot)
      return snapshot;
   Chain chain;
   for (const Recipe& recipe : recipes)
   {
      if (!recipe.parsed || Settings::Compatibility::GetEffectiveOption(recipe.key, Settings::Get<bool>(recipe.key) ? 1 : 0) == 0)
         continue;
      Link& link = chain.emplace_back();
      link.mode = recipe.mode;
      link.identity = recipe.identity;
      link.model = recipe.model;
      link.stage = recipe.stage;
      link.recipe = *recipe.parsed;
      link.key = std::format("{}#{:016X}", recipe.identity, recipe.content);
      if (const auto it = recipe_options.find(recipe.identity); it != recipe_options.end())
         link.filter = it->second.filter;
      for (const Recipe::Env& variable : recipe.env)
      {
         const dxp::PrimitiveValue value = FromSetting(Settings::GetValue(variable.key).value_or(ToSetting(variable.default_value)), variable.default_value);
         link.options.SetEnv(variable.name, value);
         link.key += std::format(";{}={}", variable.name, ToText(value));
      }
      // D3D12 gets the recipe's additions in Luma's space (SM5.1 with `upgrade_to_sm51: auto`), D3D11 keeps SM5.0 in space 0. In the
      // key, so the two APIs never share a cache entry.
      if (recipe.luma_space)
      {
         const int32_t space = api == Api::D3D12 ? int32_t(Resources::Bindings::GetOptions().d3d12_space) : 0;
         const dxp::PrimitiveValue value = FromSetting(Settings::Value(space), *recipe.luma_space);
         link.options.SetEnv(std::string(LUMA_SPACE), value);
         link.key += std::format(";{}={}", LUMA_SPACE, ToText(value));
      }
   }
   // Keep the same order after reloads. Global first, then game. Within each root, model-wide before stage-specific.
   std::ranges::sort(chain, {}, [](const Link& link) {
      return std::tuple(!link.identity.starts_with("Global/"), link.stage.has_value(), std::string_view(link.identity));
   });
   snapshot = std::make_shared<const Chain>(std::move(chain));
   return snapshot;
}

std::string_view GetKindName(dxp::BindingClass kind)
{
   switch (kind)
   {
   case dxp::BindingClass::Texture: return "texture";
   case dxp::BindingClass::TextureUav: return "texture uav";
   case dxp::BindingClass::RawResource: return "raw buffer";
   case dxp::BindingClass::StructuredResource: return "structured buffer";
   case dxp::BindingClass::CBuffer: return "cbuffer";
   case dxp::BindingClass::Sampler: return "sampler";
   case dxp::BindingClass::Uav: return "uav";
   case dxp::BindingClass::Temp: return "temp";
   case dxp::BindingClass::Input: return "input";
   case dxp::BindingClass::Output: return "output";
   default: return "other";
   }
}

ProbeBindingClass ToProbeBindingClass(uint8_t value)
{
   if (value <= uint8_t(ProbeBindingClass::Uav))
      return ProbeBindingClass(value);
   return ProbeBindingClass::Unknown;
}

std::vector<ProbeMatch> ToProbeMatches(const std::vector<IndexProbeMatch>& src)
{
   std::vector<ProbeMatch> out;
   out.reserve(src.size());
   for (const IndexProbeMatch& match : src)
   {
      ProbeMatch& dst = out.emplace_back();
      dst.recipe = match.recipe;
      dst.resources.reserve(match.resources.size());
      for (const IndexProbeResource& res : match.resources)
      {
         dst.resources.push_back({
            .name = res.name,
            .handle = res.handle,
            .binding_class = ToProbeBindingClass(res.binding_class),
            .slot = res.slot,
            .space = res.space,
            .accessed_components = res.accessed_components,
            .dimension = res.dimension,
            .return_type = res.return_type,
            .structure_stride = res.structure_stride,
            .semantic = res.semantic,
            .interpolation = res.interpolation,
         });
      }
      dst.immediates.reserve(match.immediates.size());
      for (const IndexProbeImmediate& imm : match.immediates)
      {
         dst.immediates.push_back({
            .name = imm.name,
            .raw_values = imm.raw_values,
            .type = imm.type,
         });
      }
   }
   return out;
}

void LoadIndex()
{
   std::scoped_lock lock(index_mutex);
   if (index_loaded)
      return;
   index_loaded = true;
   if (const std::optional<std::string> text = Cache::ReadPatchIndex())
   {
      if (auto parsed = Utils::Json::Read<IndexFile>(*text); parsed && parsed->version == PATCH_INDEX_VERSION)
         index = std::move(parsed->entries);
      else
      {
         Log::Info("Shaders: the patch index format changed or doesn't read, rebuilding index");
         index.clear();
         index_dirty = true;
      }
   }
}

void SaveIndex()
{
   std::string text;
   {
      std::scoped_lock lock(index_mutex);
      if (!index_dirty)
         return;
      index_dirty = false;
      text = Utils::Json::Write(IndexFile{.version = PATCH_INDEX_VERSION, .entries = index});
   }
   Cache::WritePatchIndex(text);
}

// What the recipe chain makes of one shader: from the index and the cache, or by running it (and writing both)
struct ChainResult
{
   std::vector<uint8_t> bytecode; // Empty when no recipe changed it
   IndexEntry entry;
   bool has_async = false;
   bool ran = false; // A recipe applies to the shader's stage
   bool cached = false;
   std::string error;
   std::string report;
};

ChainResult RunChain(const Database::Shader& shader, const Chain& chain, bool dxil, bool sync)
{
   ChainResult result;
   const ShaderModel target_model = dxil ? ShaderModel::Sm6 : ShaderModel::Sm5;
   std::string chain_key = std::format("dxp {}", DXP_VERSION_STRING);
   std::vector<const Link*> links;
   for (const Link& link : chain)
   {
      if (link.model != target_model || (link.stage && *link.stage != shader.stage))
         continue;
      if (link.filter && !link.filter(shader.stage, shader.bytecode))
         continue;
      if (sync && link.mode == Mode::Async)
      {
         result.has_async = true;
         continue;
      }
      links.push_back(&link);
      chain_key += "|" + link.key;
   }
   if (links.empty())
      return result;
   result.ran = true;
   LoadIndex();
   const uint64_t key = Cache::GetPatchKey(shader.hash, chain_key);
   const std::string key_text = std::format("{:016X}", key);
   {
      std::scoped_lock lock(index_mutex);
      if (const auto it = index.find(key_text); it != index.end())
      {
         result.entry = it->second;
         result.cached = true;
      }
   }
   if (result.cached)
   {
      if (!result.entry.modified)
         return result;
      if (std::optional<Bytecode> bytecode = Cache::ReadShader(key))
      {
         result.bytecode = std::move(*bytecode);
         return result;
      }
      // The index outlived its bytecode (a cleared folder): patched again
      result.cached = false;
      result.entry = {};
   }

   // Each enabled recipe patches the previous one's output
   std::vector<uint8_t> code;
   std::map<std::string, dxp::ResourceBinding> bindings;
   for (const Link* link : links)
   {
      dxp::PatchOptions link_options = link->options;
      for (const auto& [variable, handle] : ADDED_CBUFFERS)
         link_options.SetEnv(std::string(variable), bindings.contains(std::string(handle)));
      link_options.logger = [identity = link->identity, hash = shader.hash](dxp::LogLevel level, const std::string& message) {
         if (level == dxp::LogLevel::Error)
            Log::Error("Shaders: recipe {} on 0x{:08X}: {}", identity, hash, message);
         else if (level == dxp::LogLevel::Warning)
            Log::Warning("Shaders: recipe {} on 0x{:08X}: {}", identity, hash, message);
      };
      const std::span<const uint8_t> input = code.empty() ? std::span<const uint8_t>(shader.bytecode) : std::span<const uint8_t>(code);
      std::expected<dxp::RecipeReport, std::string> report;
      try
      {
         report = std::visit([&](const auto& recipe) { return recipe->Execute(input, link_options); }, link->recipe);
      }
      catch (const std::exception& exception)
      {
         report = std::unexpected(std::string(exception.what()));
      }
      if (!report)
      {
         // Not cached: a failure may be the recipe's, fixed by editing it, which changes its key anyway
         result.error += std::format("{}: {}\n", link->identity, report.error());
         continue;
      }
#if DEVELOPMENT
      for (const dxp::StepReport& step : report->steps)
      {
         if (const dxp::ApplyRuleResults* rule = std::get_if<dxp::ApplyRuleResults>(&step.results))
            result.report += std::format("{} {}: {} matched, {} applied\n", link->identity, step.name, rule->match_count, rule->applied_count);
         else
            result.report += std::format("{} {}: {}\n", link->identity, step.name, step.success ? "done" : "skipped");
      }
#endif
      if (!report->modified || report->output_bytes.empty())
      {
         if (!report->resource_usage.empty() || !report->immediate_values.empty())
         {
            IndexProbeMatch& probe = result.entry.probes.emplace_back();
            probe.recipe = link->identity;
            probe.resources.reserve(report->resource_usage.size());
            for (const auto& [export_name, usage] : report->resource_usage)
            {
               probe.resources.push_back({
                  .name = export_name,
                  .handle = usage.handle,
                  .binding_class = uint8_t(usage.binding_class),
                  .slot = usage.register_index,
                  .space = usage.space,
                  .accessed_components = uint8_t(usage.accessed_components.to_ulong()),
                  .dimension = usage.dimension ? std::optional(uint8_t(*usage.dimension)) : std::nullopt,
                  .return_type = usage.return_type ? std::optional(uint8_t(*usage.return_type)) : std::nullopt,
                  .structure_stride = usage.structure_stride,
                  .semantic = usage.semantic ? std::optional(uint8_t(*usage.semantic)) : std::nullopt,
                  .interpolation = usage.interpolation ? std::optional(uint8_t(*usage.interpolation)) : std::nullopt,
               });
            }
            probe.immediates.reserve(report->immediate_values.size());
            for (const auto& [export_name, imm] : report->immediate_values)
            {
               probe.immediates.push_back({
                  .name = export_name,
                  .raw_values = imm.raw_values,
                  .type = uint8_t(imm.type),
               });
            }
         }
         continue;
      }
      code = std::move(report->output_bytes);
      result.entry.recipes.push_back(link->identity);
      for (auto& [handle, binding] : report->new_bindings)
         bindings.insert_or_assign(handle, binding);
   }
   if (!result.error.empty())
      return result;
   if (dxil && !code.empty() && !Compiler::IsSignedDxil(code))
   {
      if (std::expected<Bytecode, std::string> signed_dxil = Compiler::SignDxil(code))
         code = std::move(*signed_dxil);
      else
      {
         result.error += std::format("DXIL signing failed: {}\n", signed_dxil.error());
         return result;
      }
   }
   result.entry.modified = !code.empty();
   for (const auto& [handle, binding] : bindings)
      result.entry.bindings.push_back({handle, std::string(GetKindName(binding.binding_class)), binding.register_index, binding.space});
   if (result.entry.modified)
   {
      Cache::WriteShader(key, code);
      result.bytecode = std::move(code);
   }
   std::scoped_lock lock(index_mutex);
   index.insert_or_assign(key_text, result.entry);
   index_dirty = true;
   return result;
}
#endif

struct Outcome
{
   PatchInfo info;
   bool has_async = false;
   bool considered = false; // A callback or a recipe applied: it has an entry in the dev tools
   std::shared_ptr<const CompiledShader> compiled; // Null when it isn't patched (or can't be used)
};

struct Job
{
   std::weak_ptr<Store> store;
   Api api = Api::D3D11;
   std::vector<const Database::Shader*> shaders;
   bool all = false;
   bool sync = false;
#if LUMA_USE_DXP
   std::shared_ptr<const Chain> chain;
#endif
   std::vector<Outcome> outcomes;
};

// D3D12 binds Luma's cbuffers at their root slots and its textures through its table, all in its space: a binding elsewhere can't be
// read. An empty string when it's where D3D12 has it.
std::string CheckD3D12Register(const BindingInfo& binding, uint32_t entry)
{
   const uint32_t space = Resources::Bindings::GetOptions().d3d12_space;
   if (binding.kind == "cbuffer")
   {
      const std::optional<uint32_t> root_index = Resources::LumaCBuffers::GetRootIndex(entry);
      const Resources::LumaCBuffers::Options& cbuffers = Resources::LumaCBuffers::GetOptions();
      const uint32_t slot = root_index == 0 ? cbuffers.settings_slot : cbuffers.data_slot;
      if (root_index && binding.slot == slot && binding.space == space)
         return {};
      return std::format("cbuffer \"{}\" is at b{} space{}, D3D12 binds it at b{} space{} (the recipe's `space: LUMA_SPACE`)\n", binding.handle, binding.slot,
         binding.space, slot, space);
   }
   const uint32_t first = Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER;
   const uint32_t last = first + Resources::Bindings::D3D12_TEXTURE_REGISTERS - 1;
   if (binding.space == space && binding.slot >= first && binding.slot <= last)
      return {};
   return std::format("texture \"{}\" is at t{} space{}, D3D12 reads Luma's textures at t{} to t{} space{} (`space: LUMA_SPACE` and `reverse_bind`)\n",
      binding.handle, binding.slot, binding.space, first, last, space);
}

// Temps and signature inputs/outputs a recipe adds live in the shader: nothing for Luma to bind. ("other" is how older cache
// entries named them.)
bool IsInShader(std::string_view kind)
{
   return kind == "temp" || kind == "input" || kind == "output" || kind == "other";
}

// The requests of a patch's bindings, by Resources::Database name. False, with `info.error`, when one can't be had.
bool ResolveBindings(PatchInfo& info, std::vector<Request>& requests, bool d3d12)
{
   bool usable = true;
   for (BindingInfo& binding : info.bindings)
   {
      if (IsInShader(binding.kind))
      {
         binding.resolved = true;
         continue;
      }
      const std::optional<uint32_t> entry = Resources::Database::Find(Utils::Hash::Name(binding.handle));
      const auto kind_matches = [&](Resources::Database::Kind kind) {
         return (binding.kind == "cbuffer" && kind == Resources::Database::Kind::ConstantBuffer) ||
            (binding.kind == "texture" && Resources::Database::IsTexture(kind));
      };
      binding.resolved = entry && kind_matches(Resources::Database::Get(*entry).kind);
      if (!binding.resolved)
      {
         info.error += std::format("No {} named \"{}\" in Luma's resources (register {})\n", binding.kind, binding.handle, binding.slot);
         usable = false;
         continue;
      }
      if (d3d12)
      {
         if (const std::string error = CheckD3D12Register(binding, *entry); !error.empty())
         {
            info.error += error;
            usable = false;
            continue;
         }
      }
      requests.push_back({*entry, binding.slot});
   }
   return usable;
}

// Creation thread for the immediate subset, worker for the full ordered chain.
Outcome Patch(const Database::Shader& shader, const Job& job)
{
   Outcome outcome;
   PatchInfo& info = outcome.info;
   info.hash = shader.hash;
   info.stage = shader.stage;
   if (shader.bytecode.empty())
      return outcome;
   // The game's patches win over the engine's and recipes. The sync ones run here too when everything is patched again (a load).
   std::vector<uint8_t> bytecode;
   const auto apply_container = [&](ContainerPatcher patcher) {
      const std::span<const uint8_t> code = Container::GetProgramCode(shader.bytecode);
      if (code.empty())
         return;
      if (std::optional<PatchOutput> output = patcher(job.api, shader.stage, shader.hash, code, shader.bytecode))
      {
         bytecode = output->full_container ? std::move(output->bytecode) : Container::ReplaceProgramCode(shader.bytecode, output->bytecode);
         if (bytecode.empty())
            Log::Error("Shaders: the patch of 0x{:08X} isn't a valid shader container, it's ignored", shader.hash);
         else
         {
            for (PatchBinding& binding : output->bindings)
               info.bindings.push_back({std::move(binding.handle), std::move(binding.kind), binding.slot, binding.space});
         }
      }
   };
   if (options.patch_sync_container)
      apply_container(options.patch_sync_container);
   if (bytecode.empty() && options.patch_sync)
      bytecode = RunCallback(options.patch_sync, shader);
   if (bytecode.empty() && engine_patcher)
      apply_container(engine_patcher);
   if (bytecode.empty() && !job.sync && options.patch_async)
      bytecode = RunCallback(options.patch_async, shader);
   info.callback = !bytecode.empty();
   outcome.considered = info.callback;
#if LUMA_USE_DXP
   if (bytecode.empty() && job.chain && !job.chain->empty())
   {
      const std::optional<Container::Program> program = Container::GetProgram(shader.bytecode);
      const bool dxil = program && program->dxil;
      ChainResult result = RunChain(shader, *job.chain, dxil, job.sync);
      outcome.has_async = result.has_async;
      outcome.considered = result.ran;
      info.cached = result.cached;
      info.recipes = std::move(result.entry.recipes);
      info.probes = ToProbeMatches(result.entry.probes);
      info.error = std::move(result.error);
      info.report = std::move(result.report);
      for (IndexBinding& binding : result.entry.bindings)
         info.bindings.push_back({std::move(binding.handle), std::move(binding.kind), binding.slot, binding.space});
      bytecode = std::move(result.bytecode);
   }
#endif
   if (bytecode.empty())
      return outcome;
   std::vector<Request> requests;
   if (!info.error.empty() || !ResolveBindings(info, requests, job.api == Api::D3D12))
      return outcome;
#if DEVELOPMENT || TEST
   if (!info.cached)
      Dump(shader, bytecode);
#endif
   auto compiled = std::make_shared<CompiledShader>();
   compiled->bytecode = std::move(bytecode);
   compiled->requests = std::move(requests);
   outcome.compiled = std::move(compiled);
   return outcome;
}

// Creation or presenting thread. No patching lock spans Variants::Update.
System::Jobs::Outcome Publish(Store& store, Job& job)
{
   State& state = store.patching;
   std::vector<Variants::Variant> changed;
   std::vector<uint32_t> removed;
   uint32_t patched = 0;
   uint32_t cached = 0;
   uint32_t failed = 0;
#if DEVELOPMENT || TEST
   for (Outcome& outcome : job.outcomes)
   {
      if (!outcome.compiled)
         continue;
      if (std::string errors = Invariants::CheckVariant(store.api, outcome.info.hash, outcome.info.callback ? "the game's bytecode patch" : "a recipe's patch", *outcome.compiled);
         !errors.empty())
      {
         outcome.compiled.reset();
         outcome.info.error = std::move(errors);
      }
   }
#endif
   struct ProbeNotice
   {
      uint32_t hash = 0;
      ShaderStage stage = ShaderStage::Pixel;
      std::vector<ProbeMatch> probes;
   };

   std::vector<ProbeNotice> notices;
   {
      std::scoped_lock lock(state.patches_mutex);
      for (Outcome& outcome : job.outcomes)
      {
         const uint32_t hash = outcome.info.hash;
         if (state.sync_patched.contains(hash))
            continue;
         if (job.sync && outcome.info.callback && loaded)
            state.sync_patched.insert(hash);
         const bool considered = outcome.considered;
         outcome.info.patched = outcome.compiled && loaded;
         if (outcome.info.patched)
         {
            std::string file = outcome.info.callback ? "the game's bytecode patch" : "";
            for (const std::string& recipe : outcome.info.recipes)
               file += (file.empty() ? "" : ", ") + recipe;
            changed.push_back(MakeVariant(hash, std::move(file), std::move(outcome.compiled)));
            patched++;
            cached += outcome.info.cached;
         }
         else
         {
            removed.push_back(hash);
            failed += !outcome.info.error.empty();
         }
         const auto prev_it = state.patches.find(hash);
         const bool had_probes = prev_it != state.patches.end() && !prev_it->second.probes.empty();
         const bool has_probes = !outcome.info.probes.empty();
         if (has_probes || had_probes)
            notices.push_back({hash, outcome.info.stage, outcome.info.probes});
         if (considered)
            state.patches.insert_or_assign(hash, std::move(outcome.info));
         else
            state.patches.erase(hash);
      }
   }
   Variants::Update(store, Variants::Source::Patch, std::move(changed), removed);
   state.generation.fetch_add(1, std::memory_order_release);
   if (!notices.empty())
   {
      std::vector<ProbeObserver> observers;
      {
         std::scoped_lock lock(probe_observers_mutex);
         observers = probe_observers;
      }
      for (const ProbeObserver observer : observers)
      {
         for (const ProbeNotice& notice : notices)
            observer(store, notice.hash, notice.stage, notice.probes);
      }
   }
   if (job.sync)
      return {};
   state.running = false;
   if (failed)
      return {true, std::format("{} shader patch{} failed, see the Patches tab", failed, failed == 1 ? "" : "es")};
   // A job for shaders the game just created has nothing to say: only a job patching everything again reports
   if (!job.all)
      return {};
   return {false, std::format("Patches ready: {} shader{} patched, {} from the cache", patched, patched == 1 ? "" : "s", cached)};
}

void PatchAllAgain()
{
   for (const std::shared_ptr<Store>& store : GetStores())
   {
      std::scoped_lock lock(store->patching.shaders_mutex);
      ++store->patching.revision;
      store->patching.patch_all = true;
   }
}

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value&)
{
   if (std::holds_alternative<Settings::Sources::Recipe>(setting.source))
   {
#if LUMA_USE_DXP
      {
         std::scoped_lock lock(recipes_mutex);
         chains.clear();
      }
#endif
      PatchAllAgain();
   }
}

// Presenting thread
void QueueJob(const std::shared_ptr<Store>& store)
{
   State& state = store->patching;
   if (state.running)
      return;
   auto job = std::make_shared<Job>();
   job->store = store;
   job->api = store->api;
   {
      std::scoped_lock lock(state.shaders_mutex);
      if (!state.patch_all && state.pending.empty())
         return;
      state.running = true;
      job->all = state.patch_all.exchange(false, std::memory_order_acq_rel);
      if (job->all)
      {
         state.pending.clear();
         job->shaders = state.created;
      }
      else
         job->shaders.swap(state.pending);
   }
   if (job->shaders.empty())
   {
      state.generation.fetch_add(1, std::memory_order_release);
      state.running = false;
      return;
   }
#if LUMA_USE_DXP
   job->chain = MakeChain(store->api);
#endif
   System::Jobs::Queue(
      "Patching shaders",
      [job] {
         const uint32_t total = uint32_t(job->shaders.size());
         System::Jobs::SetProgress(0, total);
         job->outcomes.reserve(total);
         for (const Database::Shader* shader : job->shaders)
         {
            if (job->store.expired())
               break;
            job->outcomes.push_back(Patch(*shader, *job));
            System::Jobs::SetProgress(uint32_t(job->outcomes.size()), total);
         }
      },
      [job] {
         const std::shared_ptr<Store> store = job->store.lock();
         return store ? Publish(*store, *job) : System::Jobs::Outcome{};
      });
}
} // namespace

void SetOptions(const Options& set)
{
   options = set;
}

void SetEnginePatcher(ContainerPatcher patcher)
{
   engine_patcher = patcher;
}

const Options& GetOptions()
{
   return options;
}

void UseGlobalRecipe(std::string_view identity)
{
   if (!identity.starts_with("Global/"))
   {
      Log::Warning("Shaders: global recipe identity {} must start with Global/", identity);
      return;
   }
   global_recipes.emplace(identity);
}

void SetRecipeDefaultEnabled(std::string_view identity, bool enabled)
{
   recipe_options[std::string(identity)].default_enabled = enabled;
}

void SetRecipeMode(std::string_view identity, Mode mode)
{
   recipe_options[std::string(identity)].mode = mode;
}

void SetRecipeFilter(std::string_view identity, RecipeFilter filter)
{
   recipe_options[std::string(identity)].filter = filter;
}

void Register()
{
#if LUMA_USE_DXP
   has_sync_recipes = std::ranges::any_of(recipe_options, [](const auto& item) { return item.second.mode == Mode::Sync; });
   ReadRecipes();
   if (!recipes.empty())
      Log::Info("Shaders: found {} recipe{}", recipes.size(), recipes.size() == 1 ? "" : "s");
   // A recipe can be added after startup. Keep original bytecode and pipeline descriptions even with an empty Recipes folder.
   needed = true;
#else
   std::error_code error;
   if (std::filesystem::exists(System::Paths::GetRecipes(), error) && !std::filesystem::is_empty(System::Paths::GetRecipes(), error))
      Log::Warning("Shaders: this build has no DXP (UseLumaDXP), the recipes are ignored");
#endif
   needed |= options.patch_sync != nullptr || options.patch_sync_container != nullptr || engine_patcher != nullptr || options.patch_async != nullptr;
   if (needed)
      Settings::AddChangeListener(&OnSettingChanged);
}

bool IsSupported()
{
#if LUMA_USE_DXP
   return Shaders::IsSupported();
#else
   return Shaders::IsSupported() && IsNeeded();
#endif
}

bool IsNeeded()
{
   return needed;
}

void TrackShader(Store& store, const Database::Shader& shader)
{
   if (!needed || shader.bytecode.empty())
      return;
   State& state = store.patching;
   std::unique_lock lock(state.shaders_mutex);
   const auto [it, inserted] = state.creators.try_emplace(shader.hash);
   // References survive a rehash while the lock is released. Don't wait on a reentrant call from the callback.
   std::thread::id& creator = it->second;
   if (!inserted)
   {
      if (creator != std::this_thread::get_id())
         state.published.wait(lock, [&] { return creator == std::thread::id{}; });
      return;
   }
   if (!loaded || (!options.patch_sync && !options.patch_sync_container && !engine_patcher && !has_sync_recipes))
   {
      state.created.push_back(&shader);
      state.pending.push_back(&shader);
      return;
   }
   creator = std::this_thread::get_id();
   const uint64_t revision = state.revision;
   lock.unlock();

   Job job;
   job.api = store.api;
   job.sync = true;
#if LUMA_USE_DXP
   if (has_sync_recipes)
      job.chain = MakeChain(store.api);
#endif
   Outcome outcome = Patch(shader, job);
   // Only the game's callback permanently wins. A mixed chain starts again from the original on the worker.
   const bool pending = !outcome.info.callback && (!has_sync_recipes || options.patch_async || outcome.has_async);
   if (outcome.considered)
   {
      job.outcomes.push_back(std::move(outcome));
      Publish(store, job);
      // An unload may have removed this hash between recording it and publishing the variant.
      if (!loaded)
         Variants::Update(store, Variants::Source::Patch, {}, std::span(&shader.hash, 1));
   }

   // A full job must never race the immediate publication for this hash. Catch up if it already took its snapshot.
   lock.lock();
   state.created.push_back(&shader);
   if (pending || revision != state.revision)
      state.pending.push_back(&shader);
   creator = {};
   lock.unlock();
   state.published.notify_all();
}

void PublishCompleted()
{
#if LUMA_USE_DXP
   // One writer across devices, including frames with only creation-time patches.
   if (index_dirty && !saving_index)
   {
      saving_index = true;
      System::Jobs::Queue("Saving patch index", SaveIndex, [] {
         saving_index = false;
         return System::Jobs::Outcome{};
      });
   }
#endif
   if (!needed || !loaded)
      return;
   for (const std::shared_ptr<Store>& store : GetStores())
      QueueJob(store);
}

void Reload()
{
#if LUMA_USE_DXP
   for (const Settings::Setting* setting : ReadRecipes())
      Settings::Storage::ApplySaved(*setting);
   {
      std::scoped_lock lock(recipes_mutex);
      chains.clear();
   }
#endif
   PatchAllAgain();
   Log::Info("Shaders: reloading the patches");
}

void SetLoaded(bool value)
{
   if (loaded.exchange(value) == value)
      return;
   if (value)
   {
      PatchAllAgain();
      Log::Info("Shaders: patches loaded");
      return;
   }
   for (const std::shared_ptr<Store>& store : GetStores())
   {
      State& state = store->patching;
      std::vector<uint32_t> removed;
      {
         std::scoped_lock lock(state.patches_mutex);
         for (auto& [hash, info] : state.patches)
         {
            removed.push_back(hash);
            info.patched = false;
         }
         state.sync_patched.clear();
      }
      Variants::Update(*store, Variants::Source::Patch, {}, removed);
      state.generation.fetch_add(1, std::memory_order_release);
   }
   Log::Info("Shaders: patches unloaded");
}

bool IsLoaded()
{
   return loaded.load(std::memory_order_acquire);
}

Status GetStatus(const Store* store)
{
   Status status = {.needed = needed, .loaded = loaded};
#if LUMA_USE_DXP
   {
      std::scoped_lock lock(recipes_mutex);
      status.recipes = uint32_t(recipes.size());
      status.broken_recipes = uint32_t(std::ranges::count_if(recipes, [](const Recipe& recipe) { return !recipe.error.empty(); }));
   }
#endif
   if (!store)
      return status;
   const State& state = store->patching;
   status.running = (status.loaded && state.patch_all) || state.running;
   status.generation = state.generation.load(std::memory_order_acquire);
   {
      std::scoped_lock lock(state.shaders_mutex);
      status.pending = uint32_t(state.pending.size());
   }
   std::scoped_lock lock(state.patches_mutex);
   status.shaders = uint32_t(state.patches.size());
   for (const auto& [hash, info] : state.patches)
   {
      if (info.patched)
         status.patched++;
      else if (!info.error.empty())
         status.failed++;
      else
         status.unmatched++;
   }
   return status;
}

std::vector<RecipeInfo> GetRecipes([[maybe_unused]] const Store* store)
{
   std::vector<RecipeInfo> list;
#if LUMA_USE_DXP
   {
      std::scoped_lock lock(recipes_mutex);
      for (const Recipe& recipe : recipes)
      {
         RecipeInfo& info = list.emplace_back();
         info.identity = recipe.identity;
         info.path = recipe.path;
         info.name = recipe.name;
         info.description = recipe.description;
         info.shader_model = recipe.model == ShaderModel::Sm6 ? "SM6" : "SM5";
         info.stage = recipe.stage_name;
         info.key = recipe.key;
         info.mode = recipe.mode;
         info.enabled = Settings::Get<bool>(recipe.key);
         info.registered = recipe.registered;
         info.error = recipe.error;
         for (const Recipe::Env& variable : recipe.env)
         {
            const std::optional<Settings::Value> value = Settings::GetValue(variable.key);
            info.env.push_back({variable.name, variable.label, variable.key, ToText(variable.default_value),
               value ? ToText(FromSetting(*value, variable.default_value)) : ToText(variable.default_value)});
         }
      }
   }
   if (!store)
      return list;
   std::scoped_lock lock(store->patching.patches_mutex);
   for (const auto& [hash, patch] : store->patching.patches)
   {
      for (const std::string& identity : patch.recipes)
      {
         if (const auto it = std::ranges::find(list, identity, &RecipeInfo::identity); it != list.end() && patch.patched)
            it->matched++;
      }
      for (const ProbeMatch& probe : patch.probes)
      {
         if (const auto it = std::ranges::find(list, probe.recipe, &RecipeInfo::identity); it != list.end())
            it->matched++;
      }
   }
#endif
   return list;
}

std::vector<PatchInfo> GetPatches(const Store& store)
{
   std::scoped_lock lock(store.patching.patches_mutex);
   std::vector<PatchInfo> list;
   list.reserve(store.patching.patches.size());
   for (const auto& [hash, info] : store.patching.patches)
      list.push_back(info);
   return list;
}

std::optional<PatchInfo> FindPatch(const Store& store, uint32_t hash)
{
   std::scoped_lock lock(store.patching.patches_mutex);
   const auto it = store.patching.patches.find(hash);
   return it != store.patching.patches.end() ? std::optional(it->second) : std::nullopt;
}

void AddProbeObserver(ProbeObserver observer)
{
   if (!observer)
      return;
   std::scoped_lock lock(probe_observers_mutex);
   if (!std::ranges::contains(probe_observers, observer))
      probe_observers.push_back(observer);
}

std::vector<ProbeMatch> FindProbes(const Store& store, uint32_t hash)
{
   std::scoped_lock lock(store.patching.patches_mutex);
   const auto it = store.patching.patches.find(hash);
   return it != store.patching.patches.end() ? it->second.probes : std::vector<ProbeMatch>{};
}

std::vector<std::pair<uint32_t, std::vector<ProbeMatch>>> GetAllProbes(const Store& store)
{
   std::scoped_lock lock(store.patching.patches_mutex);
   std::vector<std::pair<uint32_t, std::vector<ProbeMatch>>> list;
   for (const auto& [hash, info] : store.patching.patches)
   {
      if (!info.probes.empty())
         list.emplace_back(hash, info.probes);
   }
   return list;
}
} // namespace Patching
} // namespace Shaders
} // namespace Luma
