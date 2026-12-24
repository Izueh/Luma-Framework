#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderKeys.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Common/DeviceTable.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderCache.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderDefines.hpp"
#include "Shaders/ShaderFiles.hpp"
#include "Shaders/ShaderInvariants.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderStore.hpp"
#include "System/JobQueue.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "System/Paths.hpp"
#include "Utils/Debug.hpp"
#include "Utils/Hash.hpp"
#include "Log/Log.hpp"
#include "Notifications/NotificationsModule.hpp"

namespace Luma {
namespace Shaders {
namespace {
std::atomic<uint64_t> frame = 0;

// Decided by Start, before the hooks
bool started = false;
bool needed = false;
std::atomic<bool> builds = false;
std::mutex registration_mutex;
std::atomic<uint64_t> custom_revision = 0;
// Replacement file hashes, added by each scan. Never held with another lock.
std::mutex replaced_mutex;
std::unordered_set<uint32_t> replaced;

DeviceTable<std::shared_ptr<Store>> device_stores;

// Live devices' stores, for what applies to all of them (a define change) and for the dev tools. Never held with another lock.
std::mutex stores_mutex;
std::vector<std::weak_ptr<Store>> stores;
std::weak_ptr<Store> shown;
std::atomic<uint32_t> active_builds = 0;

struct FileStamp
{
   std::filesystem::path path;
   std::filesystem::file_time_type write_time{};
   uintmax_t size = 0;
};

struct CompiledCacheEntry
{
   std::shared_ptr<const CompiledShader> compiled;
   std::string messages;
   std::vector<FileStamp> dependencies;
};

// In-memory dependency-stamped shader cache so unchanged files skip preprocessing and disk cache on Reload()
std::mutex compiled_cache_mutex;
std::unordered_map<std::string, CompiledCacheEntry> compiled_cache;

std::string MakeCompiledCacheKey(Api build_api, std::string_view file, std::string_view target, std::string_view entry, std::span<const Compiler::Define> defines)
{
   std::string key = std::format("{}|{}|{}|{}", int(build_api), file, target, entry);
   for (const Compiler::Define& define : defines)
   {
      key.push_back('|');
      key.append(define.name);
      key.push_back('=');
      key.append(define.value);
   }
   return key;
}

std::vector<FileStamp> SnapshotDependencies(std::span<const std::filesystem::path> paths)
{
   std::vector<FileStamp> stamps;
   stamps.reserve(paths.size());
   for (const std::filesystem::path& path : paths)
   {
      std::error_code ec_time;
      std::error_code ec_size;
      const auto write_time = std::filesystem::last_write_time(path, ec_time);
      const auto file_size = std::filesystem::file_size(path, ec_size);
      if (!ec_time && !ec_size)
         stamps.push_back({path, write_time, file_size});
   }
   return stamps;
}

bool DependenciesUnchanged(std::span<const FileStamp> stamps)
{
   if (stamps.empty())
      return false;
   for (const FileStamp& stamp : stamps)
   {
      std::error_code ec_time;
      std::error_code ec_size;
      const auto write_time = std::filesystem::last_write_time(stamp.path, ec_time);
      const auto file_size = std::filesystem::file_size(stamp.path, ec_size);
      if (ec_time || ec_size || write_time != stamp.write_time || file_size != stamp.size)
         return false;
   }
   return true;
}

struct Build
{
   std::vector<Variants::Variant> replacements;
   std::vector<std::pair<uint32_t, Resources::Database::ShaderState>> luma_shaders;
   BuildInfo info;
};

struct Result
{
   std::shared_ptr<const CompiledShader> compiled;
   std::string messages;
   bool failed = false;
};

// "ps_5_0": the pixel stage
ShaderStage GetStage(std::string_view target)
{
   constexpr std::string_view PREFIXES[] = {"vs", "hs", "ds", "gs", "ps", "cs", "as", "ms"};
   for (size_t i = 0; i < std::size(PREFIXES); i++)
   {
      if (target.starts_with(PREFIXES[i]))
         return ShaderStage(i);
   }
   return ShaderStage::Pixel;
}

// A custom shader is told its stage, so one file can hold several
std::string_view GetStageDefine(ShaderStage stage)
{
   switch (stage)
   {
   case ShaderStage::Vertex: return "VS";
   case ShaderStage::Geometry: return "GS";
   case ShaderStage::Pixel: return "PS";
   case ShaderStage::Compute: return "CS";
   case ShaderStage::Amplification: return "AS";
   case ShaderStage::Mesh: return "MS";
   default: return {};
   }
}

// What the bytecode requests from Resources::Database: Luma's cbuffers at the game's slots whatever its reflection says (they're
// bound to every stage running a Luma shader), and the other entries its cbuffers and textures are named after, at their registers (a
// texture on D3D12 in Luma's table: LUMA_TEXTURE_SPACE). A texture is a .dds one or a runtime one (a game pass's, "fg_hudless").
std::shared_ptr<const CompiledShader> MakeCompiledShader(Bytecode bytecode)
{
   auto compiled = std::make_shared<CompiledShader>();
   compiled->requests = Resources::LumaCBuffers::GetRequests();
   for (const Compiler::Binding& binding : Compiler::ReflectConstantBufferBindings(bytecode))
   {
      const std::optional<uint32_t> entry = Resources::Database::Find(Utils::Hash::Name(binding.name));
      if (entry && Resources::Database::Get(*entry).kind == Resources::Database::Kind::ConstantBuffer &&
         !std::ranges::contains(compiled->requests, *entry, &Request::entry))
         compiled->requests.push_back({*entry, binding.slot});
   }
   for (const Compiler::Binding& binding : Compiler::ReflectTextureBindings(bytecode))
   {
      const std::optional<uint32_t> entry = Resources::Database::Find(Utils::Hash::Name(binding.name));
      if (entry && Resources::Database::IsTexture(Resources::Database::Get(*entry).kind) && !std::ranges::contains(compiled->requests, *entry, &Request::entry))
         compiled->requests.push_back({*entry, binding.slot});
   }
   compiled->bytecode = std::move(bytecode);
   return compiled;
}

// Worker thread. From the cache when the preprocessed source was compiled before.
Result Compile(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Compiler::Define> defines, std::string_view declared,
   Api build_api, std::string_view entry, BuildInfo& info)
{
   const std::string target = GetTarget(declared, build_api);
   if (target.empty())
   {
      info.failed++;
      return {nullptr, std::format("target {} is DXIL (Shader Model 6), which {} doesn't support: the game's shader runs", declared, GetName(build_api)), true};
   }
   const std::string cache_key = MakeCompiledCacheKey(build_api, file, target, entry, defines);
   {
      std::scoped_lock lock(compiled_cache_mutex);
      if (const auto it = compiled_cache.find(cache_key); it != compiled_cache.end() && DependenciesUnchanged(it->second.dependencies))
      {
         info.cached++;
         return {it->second.compiled, it->second.messages, false};
      }
   }
   const Compiler::Preprocessed preprocessed = Compiler::Preprocess(roots, file, defines, target);
   if (preprocessed.failed)
   {
      info.failed++;
      return {nullptr, preprocessed.messages, true};
   }
   const uint64_t key = Cache::GetKey(preprocessed.text, target, entry);
   if (std::optional<Bytecode> cached = Cache::ReadShader(key))
   {
      info.cached++;
      auto compiled_shader = MakeCompiledShader(std::move(*cached));
      std::vector<FileStamp> stamps = SnapshotDependencies(preprocessed.dependencies);
      if (!stamps.empty())
      {
         std::scoped_lock lock(compiled_cache_mutex);
         compiled_cache.insert_or_assign(cache_key, CompiledCacheEntry{compiled_shader, {}, std::move(stamps)});
      }
      return {std::move(compiled_shader)};
   }
   Compiler::Compiled compiled = Compiler::Compile(roots, file, defines, target, entry);
   if (compiled.failed)
   {
      info.failed++;
      return {nullptr, std::move(compiled.messages), true};
   }
   info.compiled++;
   Cache::WriteShader(key, compiled.bytecode);
   auto compiled_shader = MakeCompiledShader(std::move(compiled.bytecode));
   std::vector<FileStamp> stamps = SnapshotDependencies(preprocessed.dependencies);
   if (!stamps.empty())
   {
      std::scoped_lock lock(compiled_cache_mutex);
      compiled_cache.insert_or_assign(cache_key, CompiledCacheEntry{compiled_shader, compiled.messages, std::move(stamps)});
   }
   return {std::move(compiled_shader), std::move(compiled.messages)};
}

// The log of failures, and of warnings in Development and Test builds
void AddMessages(BuildInfo& info, std::string_view file, const Result& result)
{
#if !DEVELOPMENT && !TEST
   if (!result.failed)
      return;
#endif
   if (!result.messages.empty())
      info.errors += std::format("{}: {}\n", file, result.messages);
}

// Two files replacing one hash: usually a renamed file left from an older version of the mod. The first by path wins.
void WarnAboutDuplicates(const std::vector<Files::File>& files)
{
   std::unordered_map<uint32_t, const Files::File*> by_hash;
   for (const Files::File& file : files)
   {
      if (file.kind != Files::Kind::Replacement)
         continue;
      for (const Files::Hash& hash : file.hashes)
      {
         const auto [it, added] = by_hash.try_emplace(hash.value, &file);
         if (added || it->second == &file)
            continue;
#if DEVELOPMENT || TEST
         Notifications::Post(Notifications::Kind::Warning, std::format("Shaders: {} and {} both replace 0x{:08X}", it->second->path, file.path, hash.value));
#else
         Notifications::Post(Notifications::Kind::Warning, "It seems like you have duplicate shaders in your \"Luma\" folder, please delete it and re-apply the files "
                                                           "from the latest version of the mod.");
#endif
         return;
      }
   }
}

void AddReplaced(const std::vector<Files::File>& files)
{
   std::unordered_map<uint32_t, std::string> file_names;
   {
      std::scoped_lock lock(replaced_mutex);
      for (const Files::File& file : files)
      {
         std::string_view prefix = std::string_view(file.name).substr(0, file.name.find("0x"));
         if (prefix.ends_with('_') || prefix.ends_with('.'))
            prefix.remove_suffix(1);
         for (const Files::Hash& hash : file.hashes)
         {
            replaced.insert(hash.value);
            if (!prefix.empty())
               file_names.try_emplace(hash.value, prefix);
         }
      }
   }
   Database::SetFileNames(std::move(file_names));
}

// Worker threads (all shaders in parallel via System::Jobs). Stops when the device is released.
Build Run(std::vector<Compiler::Define> defines, Api build_api, const std::weak_ptr<Store>& store, System::Jobs::Concurrency concurrency, const Files::File* custom = nullptr)
{
   const std::span<const std::filesystem::path> roots = System::Paths::GetShaderRoots();
   const auto files = custom ? std::vector<Files::File>{*custom} : Files::Scan(roots);
   if (!custom)
      AddReplaced(files);
   Build build;

   struct Task
   {
      bool is_replacement = false;
      std::string_view file_path;
      std::string_view file_name;
      std::string_view target;
      std::string_view entry;
      uint32_t hash_value = 0;
      uint32_t entry_index = 0;
      uint32_t priority = 0;
      std::vector<Compiler::Define> task_defines;
   };

   struct TaskResult
   {
      bool completed = false;
      Result result;
      BuildInfo stats;
   };

   std::vector<Task> tasks;
   for (const Files::File& file : files)
   {
      if (file.kind == Files::Kind::Replacement)
      {
         for (const Files::Hash& hash : file.hashes)
         {
            std::vector<Compiler::Define> hash_defines = defines;
            hash_defines.push_back({"_" + hash.text, "1"});
            uint32_t priority = 0;
            if (const Database::Shader* shader = Database::Find(hash.value))
               priority = shader->objects.load(std::memory_order_relaxed) > 0 ? 2 : 1;
            tasks.push_back({
               .is_replacement = true,
               .file_path = file.path,
               .file_name = file.name,
               .target = file.target,
               .entry = "main",
               .hash_value = hash.value,
               .priority = priority,
               .task_defines = std::move(hash_defines),
            });
         }
      }
      for (const Files::Declaration& declared : file.declarations)
      {
         const std::optional<uint32_t> entry = Resources::Database::Find(Utils::Hash::Name(declared.name));
         if (!entry)
            continue;
         std::vector<Compiler::Define> shader_defines = defines;
         if (const std::string_view stage = GetStageDefine(GetStage(declared.target)); !stage.empty())
            shader_defines.push_back({std::string(stage), "1"});
         for (const auto& [name, value] : declared.defines)
            shader_defines.push_back({name, value});
         tasks.push_back({
            .is_replacement = false,
            .file_path = file.path,
            .file_name = file.name,
            .target = declared.target,
            .entry = declared.entry,
            .entry_index = *entry,
            .priority = 3,
            .task_defines = std::move(shader_defines),
         });
      }
   }

   std::ranges::stable_sort(tasks, std::greater<>{}, &Task::priority);

   const uint32_t total = uint32_t(tasks.size());
   System::Jobs::SetProgress(0, total);
   if (tasks.empty())
      return build;

   std::vector<TaskResult> results(tasks.size());
   std::atomic<uint32_t> done{0};
   const std::thread::id calling_thread = std::this_thread::get_id();

   System::Jobs::ParallelFor(
      tasks.size(),
      [&](size_t i) {
         if (store.expired())
            return;
         const Task& task = tasks[i];
         TaskResult& out = results[i];
         out.result = Compile(roots, task.file_path, task.task_defines, task.target, build_api, task.entry, out.stats);
         out.completed = true;
         const uint32_t finished = done.fetch_add(1, std::memory_order_relaxed) + 1;
         if (std::this_thread::get_id() == calling_thread)
            System::Jobs::SetProgress(finished, total);
      },
      concurrency);

   for (size_t i = 0; i < tasks.size(); i++)
   {
      if (!results[i].completed)
         continue;
      const Task& task = tasks[i];
      TaskResult& out = results[i];
      build.info.compiled += out.stats.compiled;
      build.info.cached += out.stats.cached;
      build.info.failed += out.stats.failed;
      AddMessages(build.info, task.file_name, out.result);
      if (task.is_replacement)
      {
         build.replacements.push_back({.hash = task.hash_value,
            .source = Variants::Source::File,
            .priority = Variants::FILE_PRIORITY,
            .file = std::string(task.file_path),
            .compiled = std::move(out.result.compiled),
            .messages = std::move(out.result.messages),
            .failed = out.result.failed});
      }
      else
      {
         build.luma_shaders.push_back({task.entry_index, {std::move(out.result.compiled), std::move(out.result.messages), out.result.failed}});
      }
   }
   return build;
}

enum class BuildMode
{
   Async, // Full build on a worker thread (live reloads)
   Synchronous, // All shaders synchronously on device creation
};

// Per-process in-memory cache of compiled bytecode (immutable CompiledShader shared_ptrs) keyed by (api, defines).
// Device-specific GPU shader/PSO objects are still created per device inside Publish(), so multi-device engines (e.g. UE4 probe
// devices) only preprocess/compile once per process. Cleared on Reload() so disk edits are picked up.
struct ProcessBuildEntry
{
   Api api = Api::D3D11;
   std::vector<Compiler::Define> defines;
   Build build;
};

std::mutex process_builds_mutex;
std::vector<ProcessBuildEntry> process_builds;

std::optional<Build> FindProcessBuild(Api api, const std::vector<Compiler::Define>& defines)
{
   std::scoped_lock lock(process_builds_mutex);
   for (const ProcessBuildEntry& entry : process_builds)
   {
      if (entry.api == api && entry.defines == defines)
         return entry.build;
   }
   return std::nullopt;
}

void StoreProcessBuild(Api api, const std::vector<Compiler::Define>& defines, const Build& build, uint64_t revision)
{
   std::scoped_lock lock(process_builds_mutex);
   if (revision != custom_revision)
      return;
   for (ProcessBuildEntry& entry : process_builds)
   {
      if (entry.api == api && entry.defines == defines)
      {
         entry.build = build;
         return;
      }
   }
   process_builds.push_back({api, defines, build});
}

void ClearProcessBuilds()
{
   std::scoped_lock lock(process_builds_mutex);
   process_builds.clear();
}

void StartBuild(const std::shared_ptr<Store>& store, BuildMode mode = BuildMode::Async);

// Presenting thread
System::Jobs::Outcome Publish(const std::shared_ptr<Store>& alive, Build build, const std::vector<Compiler::Define>& compiled_defines)
{
   Store& store = *alive;
#if DEVELOPMENT || TEST
   for (Variants::Variant& replacement : build.replacements)
   {
      if (!replacement.compiled)
         continue;
      if (const std::string errors = Invariants::CheckVariant(store.api, replacement.hash, replacement.file, *replacement.compiled); !errors.empty())
      {
         replacement.compiled.reset();
         replacement.rejected = true;
         replacement.messages += errors;
         build.info.errors += std::format("{} (0x{:08X}): {}", replacement.file, replacement.hash, errors);
      }
   }
#endif
   Defines::SetCompiled(compiled_defines);
   Variants::Publish(store, Variants::Source::File, std::move(build.replacements));
   Resources::Database::PublishShaders(store, std::move(build.luma_shaders));
   const BuildInfo& info = build.info;
   Log::Info("Shaders: {} compiled, {} from the cache, {} failed for {}", info.compiled, info.cached, info.failed, GetName(store.api));
   if (!info.errors.empty())
      Log::Warning("Shaders: {}", info.errors);
#if !DEVELOPMENT && !TEST
   // A user can't fix a shader: the install is broken. Once, as a reload compiles the same files.
   static std::atomic<bool> warned_failure = false;
   if (info.failed != 0 && !warned_failure.exchange(true))
      Notifications::Post(Notifications::Kind::Error, "Some of the shader files are missing from the \"Luma\" folder, or failed to compile for some unknown reason, "
                                                      "please re-install the mod.");
#endif
   System::Jobs::Outcome outcome = {info.failed != 0, info.failed ? std::format("{} shader{} failed to compile", info.failed, info.failed == 1 ? "" : "s") : std::format("Shaders ready: {} compiled, {} from the cache", info.compiled, info.cached)};
   {
      std::scoped_lock lock(store.last_build_mutex);
      build.info.id = store.last_build.id + 1;
      store.last_build = std::move(build.info);
   }

   store.building = false;
   if (store.reload_pending)
   {
      store.reload_pending = false;
      StartBuild(alive);
   }
   return outcome;
}

void AddApiDefines(std::vector<Compiler::Define>& defines, Api api)
{
   // The registers of Luma's cbuffers depend on the API, and D3D12 has its own (LUMA_TEXTURE_SPACE)
   for (const Compiler::Define& register_define : Resources::LumaCBuffers::GetDefines(api))
   {
      const auto it = std::ranges::find(defines, register_define.name, &Compiler::Define::name);
      if (it != defines.end())
         it->value = register_define.value;
      else
         defines.push_back(register_define);
   }
   // "#if _D3D12" in shaders of games that run on multiple APIs
   defines.push_back({"_D3D11", api == Api::D3D11 ? "1" : "0"});
   defines.push_back({"_D3D12", api == Api::D3D12 ? "1" : "0"});
   defines.push_back({"_VULKAN", api == Api::Vulkan ? "1" : "0"});
}

// The presenting thread, or a creation before the store is shared
void StartBuild(const std::shared_ptr<Store>& shared, BuildMode mode)
{
   Store& store = *shared;
   if (store.api == Api::Vulkan)
   {
      LUMA_UNIMPLEMENTED("Shaders::Vulkan");
      return;
   }
   if (store.building)
   {
      store.reload_pending = true;
      return;
   }
   store.building = true;
   std::vector<Compiler::Define> defines = Defines::Collect();
   std::vector<Compiler::Define> compiled_defines = defines;
   AddApiDefines(defines, store.api);
   const auto revision = custom_revision.load();
   std::weak_ptr<Store> weak = shared;
   // Reuse a completed process-wide build for this (api, defines) on device creation (0 ms for subsequent devices)
   if (mode != BuildMode::Async)
   {
      if (std::optional<Build> cached = FindProcessBuild(store.api, defines))
      {
         Publish(shared, std::move(*cached), compiled_defines);
         return;
      }
   }
   if (mode == BuildMode::Synchronous)
   {
      Build completed = Run(defines, store.api, weak, System::Jobs::Concurrency::Burst);
      if (!weak.expired())
         StoreProcessBuild(store.api, defines, completed, revision);
      Publish(shared, std::move(completed), compiled_defines);
      return;
   }
   auto build = std::make_shared<Build>();
   active_builds.fetch_add(1, std::memory_order_acq_rel);
   System::Jobs::Queue(
      "Compiling shaders",
      [build, defines, api = store.api, weak, revision] {
         *build = Run(defines, api, weak, System::Jobs::Concurrency::Background);
         if (!weak.expired())
            StoreProcessBuild(api, defines, *build, revision);
      },
      [build, compiled_defines = std::move(compiled_defines), weak] {
         active_builds.fetch_sub(1, std::memory_order_acq_rel);
         const std::shared_ptr<Store> alive = weak.lock();
         return alive ? Publish(alive, std::move(*build), compiled_defines) : System::Jobs::Outcome{};
      });
}

// Core's own shaders that share a file between entry points or defines. The ones of an optional effect are registered by its module.
void RegisterCoreShaders()
{
   using Define = std::pair<std::string_view, std::string_view>;
   static constexpr Define TABLE[] = {{"TABLE", "1"}};
   static constexpr Define COPY_MAX_SAT[] = {{"RGB_MAX_0", "1"}, {"A_SAT", "1"}};
   static constexpr Define COPY_MAX_SAT_MS[] = {{"MS", "1"}, {"RGB_MAX_0", "1"}, {"A_SAT", "1"}};
   static constexpr Define PURPLE[] = {{"COLOR", "float4(1.0,0.0,1.0,1.0)"}};
   static constexpr Define NAN_COLOR[] = {{"COLOR", "FLT_NAN"}};
   constexpr Files::CustomShader SHADERS[] = {
      {.name = "Copy_PS", .file = "Core/Luma_Copy_PS.hlsl", .target = "ps_5_0"},
      {.name = "Copy_RGBMax0_ASat_PS", .file = "Core/Luma_Copy_PS.hlsl", .target = "ps_5_0", .defines = COPY_MAX_SAT},
      {.name = "Copy_RGBMax0_ASat_MS_PS", .file = "Core/Luma_Copy_PS.hlsl", .target = "ps_5_0", .defines = COPY_MAX_SAT_MS},
      {.name = "Copy_Table_PS", .file = "Core/Luma_Copy_PS.hlsl", .target = "ps_5_0", .defines = TABLE},
      {.name = "Scale_PS", .file = "Core/Luma_Scale_PS.hlsl", .target = "ps_5_0"},
      {.name = "Scale_Table_PS", .file = "Core/Luma_Scale_PS.hlsl", .target = "ps_5_0", .defines = TABLE},
      {.name = "DrawPurple_CS", .file = "Core/Luma_DrawColor_CS.hlsl", .target = "cs_5_0", .defines = PURPLE},
      {.name = "DrawNaN_CS", .file = "Core/Luma_DrawColor_CS.hlsl", .target = "cs_5_0", .defines = NAN_COLOR},
      {.name = "DrawPurple_PS", .file = "Core/Luma_DrawColor_PS.hlsl", .target = "ps_5_0", .defines = PURPLE},
      {.name = "DrawNaN_PS", .file = "Core/Luma_DrawColor_PS.hlsl", .target = "ps_5_0", .defines = NAN_COLOR},
      {.name = "SanitizeRGBA_CS", .file = "Core/Luma_SanitizeRGBA.hlsl", .target = "cs_5_0"},
      {.name = "SanitizeRGBA_PS", .file = "Core/Luma_SanitizeRGBA.hlsl", .target = "ps_5_0"},
      {.name = "RCAS_PS", .file = "Core/Luma_RCAS_PS.hlsl", .target = "ps_5_0", .entry = "sharpen_ps"},
   };
   for (const Files::CustomShader& shader : SHADERS)
      Files::AddCustom(shader);
}

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value& value)
{
   if (!started)
      return;
   const bool is_define = std::holds_alternative<Settings::Sources::Define>(setting.source);
   const bool compile_on = setting.key == Shaders::Keys::AUTO_COMPILE.key && std::get<bool>(value);
   if ((is_define && Settings::Get(Shaders::Keys::AUTO_COMPILE)) || (compile_on && Defines::NeedsCompile()))
      Reload();
}
} // namespace

void Register()
{
   Defines::Register();
   Database::Register();
   RegisterCoreShaders();
   Settings::AddChangeListener(&OnSettingChanged);
}

void Files::RegisterCustom(File file)
{
   std::scoped_lock lock(registration_mutex);
   if (!started)
      return;
   const auto& declaration = file.declarations.front();
   const auto hash = Utils::Hash::Name(declaration.name);
   // Start may have already picked up this registration in its scan.
   if (Resources::Database::Find(hash) ||
      !Resources::Database::Register({.name_hash = hash, .name = declaration.name, .kind = Resources::Database::Kind::Shader,
         .stage = GetStage(declaration.target), .file = file.path}))
      return;
   builds = true;
   ++custom_revision;
   ClearProcessBuilds();
   for (const auto& store : GetStores())
   {
      if (store->api == Api::Vulkan)
         continue;
      auto defines = Defines::Collect();
      AddApiDefines(defines, store->api);
      auto build = std::make_shared<Build>();
      std::weak_ptr<Store> weak = store;
      ++active_builds;
      System::Jobs::Queue("Compiling " + declaration.name,
         [weak, build, defines = std::move(defines), api = store->api, file] {
            *build = Run(defines, api, weak, System::Jobs::Concurrency::Background, &file);
         },
         [weak, build] {
            --active_builds;
            if (auto alive = weak.lock())
               Resources::Database::PublishShaders(*alive, std::move(build->luma_shaders));
            return System::Jobs::Outcome{build->info.failed != 0, build->info.errors};
         });
   }
}

void Start()
{
   std::scoped_lock registration_lock(registration_mutex);
   ClearProcessBuilds();
   std::vector<std::string> overridden;
   const std::vector<Files::File> files = Files::Scan(System::Paths::GetShaderRoots(), &overridden);
   AddReplaced(files);
   WarnAboutDuplicates(files);
#if DEVELOPMENT
   // The documented override (a game's file replacing a shared one), logged so it's never by accident
   for (const std::string& path : overridden)
      Log::Info("Shaders: the game's {} overrides Global's", path);
#endif
   bool any_program = false;
   for (const Files::File& file : files)
   {
      for (const Files::Declaration& declaration : file.declarations)
      {
         any_program |= Resources::Database::Register({.name_hash = Utils::Hash::Name(declaration.name),
                                                         .name = declaration.name,
                                                         .kind = Resources::Database::Kind::Shader,
                                                         .stage = GetStage(declaration.target),
                                                         .file = file.path})
                           .has_value();
      }
   }
#if DEVELOPMENT || TEST
   needed = true;
#else
   needed = Game::Registry::HasDrawCallbacks() || Patching::IsNeeded() ||
      std::ranges::any_of(files, [](const Files::File& file) { return file.kind == Files::Kind::Replacement; });
#endif
   started = true;
   builds = needed || any_program;
}

bool IsSupported()
{
   return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12});
}

bool IsNeeded()
{
   return needed;
}

Hooks::D3D11::Functions GetD3D11Functions()
{
   using enum Hooks::D3D11::Function;
   Hooks::D3D11::Functions functions;
   if (!needed)
      return functions;
   for (const Hooks::D3D11::Function function :
      {// The database
         CreateVertexShader, CreateHullShader, CreateDomainShader, CreateGeometryShader, CreateGeometryShaderWithStreamOutput, CreatePixelShader,
         CreateComputeShader,
         // The variants, and what clears a context's state
         VSSetShader, HSSetShader, DSSetShader, GSSetShader, PSSetShader, CSSetShader, ClearState, FinishCommandList, ExecuteCommandList,
         // The resources variants request
         Draw, DrawInstanced, DrawIndexed, DrawIndexedInstanced, DrawAuto, DrawInstancedIndirect, DrawIndexedInstancedIndirect, Dispatch, DispatchIndirect})
      functions.set(size_t(function));
   return functions;
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   if (!needed)
      return functions;
   for (const Hooks::D3D12::Function function :
      {// The database, the extended root signatures, the variant pipelines
         CreatePipelineState, CreateRootSignature, CreateStateObject,
         // The variants swapped in, and what resets a list
         Reset, ClearState, SetPipelineState,
         // Luma's cbuffers at Luma's root parameters, its textures in the heaps' tails
         SetRootSignature, Draw, Dispatch, ExecuteIndirect, ExecuteBundle, CreateDescriptorHeap, SetDescriptorHeaps})
      functions.set(size_t(function));
   return functions;
}

void CreateStore(Device device, Api api)
{
   std::scoped_lock registration_lock(registration_mutex);
   auto store = std::make_shared<Store>(api);
   if (!device_stores.Emplace(Hooks::DeviceProxy::GetDeviceKey(device), store))
      return;
   if (started && builds)
      StartBuild(store, BuildMode::Synchronous);
   std::scoped_lock lock(stores_mutex);
   std::erase_if(stores, [](const std::weak_ptr<Store>& weak) { return weak.expired(); });
   stores.push_back(store);
}

void DestroyStore(Device device)
{
   device_stores.Erase(Hooks::DeviceProxy::GetDeviceKey(device));
   std::scoped_lock lock(stores_mutex);
   std::erase_if(stores, [](const std::weak_ptr<Store>& weak) { return weak.expired(); });
}

std::shared_ptr<Store> GetStore(Device device)
{
   const auto* holder = device_stores.Find(Hooks::DeviceProxy::GetDeviceKey(device));
   return holder ? *holder : nullptr;
}

std::vector<std::shared_ptr<Store>> GetStores()
{
   std::vector<std::shared_ptr<Store>> live;
   std::scoped_lock lock(stores_mutex);
   for (const std::weak_ptr<Store>& weak : stores)
   {
      if (std::shared_ptr<Store> store = weak.lock())
         live.push_back(std::move(store));
   }
   return live;
}

std::shared_ptr<Store> GetShownStore()
{
   {
      std::scoped_lock lock(stores_mutex);
      if (std::shared_ptr<Store> store = shown.lock())
         return store;
   }
   std::vector<std::shared_ptr<Store>> live = GetStores();
   return live.empty() ? nullptr : live.front();
}

std::string GetTarget(std::string_view target, Api build_api)
{
   if (Compiler::IsDxilTarget(target))
      return build_api == Api::D3D12 ? std::string(target) : std::string();
   if (build_api != Api::D3D12)
      return std::string(target);
   // "ps_5_0": the stage, then the model
   const size_t separator = target.find('_');
   const std::string_view model = separator != std::string_view::npos ? target.substr(separator + 1) : std::string_view();
   // SM5.1 names Luma's space; DXBC below it runs in the same pipelines as the game's SM5.0 stages
   if (model == "4_0" || model == "4_1" || model == "5_0")
      return std::format("{}_5_1", target.substr(0, separator));
   return std::string(target);
}

bool HasReplacementFile(uint32_t hash)
{
   std::scoped_lock lock(replaced_mutex);
   return replaced.contains(hash);
}

bool IsCompiling()
{
   return active_builds.load(std::memory_order_acquire) > 0;
}

void Reload()
{
   if (!builds || IsCompiling())
      return;
   ClearProcessBuilds();
   for (const std::shared_ptr<Store>& store : GetStores())
      StartBuild(store);
}

void Unload()
{
   Variants::SetLoaded(false);
   Log::Info("Shaders: unloaded");
}

void Load()
{
   Variants::SetLoaded(true);
   Log::Info("Shaders: loaded");
   Reload();
}

void CountFrame(Device device)
{
   if (std::shared_ptr<Store> store = GetStore(device))
   {
      std::scoped_lock lock(stores_mutex);
      shown = store;
   }
   frame.fetch_add(1, std::memory_order_release);
}

uint64_t GetFrame()
{
   return frame.load(std::memory_order_acquire);
}

BuildInfo GetLastBuild(const Store& store)
{
   std::scoped_lock lock(store.last_build_mutex);
   return store.last_build;
}

BuildInfo GetLastBuild()
{
   const std::shared_ptr<Store> store = GetShownStore();
   return store ? GetLastBuild(*store) : BuildInfo();
}
} // namespace Shaders
} // namespace Luma
