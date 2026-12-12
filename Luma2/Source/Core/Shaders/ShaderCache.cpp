#include "Shaders/ShaderCache.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>

#include <Windows.h>

#include "System/Paths.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Shaders {
namespace Cache {
namespace {
// Bump when the key or Compiler's flags change, so older entries miss
constexpr uint64_t VERSION = 1;

constexpr uint64_t FNV_OFFSET = 0xCBF29CE484222325ull;
constexpr uint64_t FNV_PRIME = 0x100000001B3ull;

uint64_t Hash(std::string_view text, uint64_t hash)
{
   for (const char c : text)
   {
      hash ^= uint8_t(c);
      hash *= FNV_PRIME;
   }
   return hash;
}

std::filesystem::path GetDirectory()
{
   return System::Paths::GetShaderCache();
}

std::optional<std::string> Read(const std::filesystem::path& path)
{
   std::ifstream stream(path, std::ios::binary);
   if (!stream)
      return std::nullopt;
   return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

// Through a file of the writing thread's, renamed: a crash or another thread never leaves a partial file under the name
void Write(const std::filesystem::path& path, std::string_view data)
{
   std::error_code error;
   std::filesystem::create_directories(path.parent_path(), error);
   std::filesystem::path temporary = path;
   temporary += std::format(L".{}.tmp", GetCurrentThreadId());
   {
      std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
      stream.write(data.data(), std::streamsize(data.size()));
      if (!stream)
      {
         Log::Warning("Shaders: couldn't write {} to the cache", Utils::Strings::ToUtf8(path.filename()));
         return;
      }
   }
   std::filesystem::rename(temporary, path, error);
   if (error)
      std::filesystem::remove(temporary, error);
}

std::filesystem::path GetShaderPath(uint64_t key)
{
   return GetDirectory() / std::format(L"{:016X}.cso", key);
}

std::filesystem::path GetReflectionPath(uint32_t hash)
{
   return GetDirectory() / L"Reflection" / std::format(L"0x{:08X}.json", hash);
}
} // namespace

uint64_t GetKey(std::string_view preprocessed, std::string_view target, std::string_view entry)
{
   uint64_t hash = Hash(std::string_view(reinterpret_cast<const char*>(&VERSION), sizeof(VERSION)), FNV_OFFSET);
   size_t start = 0;
   while (start < preprocessed.size())
   {
      size_t end = preprocessed.find('\n', start);
      end = end == std::string_view::npos ? preprocessed.size() : end + 1;
      const std::string_view line = preprocessed.substr(start, end - start);
      if (!line.starts_with("#line"))
         hash = Hash(line, hash);
      start = end;
   }
   hash = Hash(target, Hash("|", hash));
   // Tag DXC flags separately from FXC so flag changes don't invalidate FXC caches
   if (const size_t sep = target.find('_'); sep != std::string_view::npos && target.substr(sep + 1).starts_with('6'))
      hash = Hash("|dxc:O3:2018", hash);
   return Hash(entry, Hash("|", hash));
}

uint64_t GetPatchKey(uint32_t hash, std::string_view patch)
{
   uint64_t key = Hash("patch|", Hash(std::string_view(reinterpret_cast<const char*>(&VERSION), sizeof(VERSION)), FNV_OFFSET));
   key = Hash(std::string_view(reinterpret_cast<const char*>(&hash), sizeof(hash)), key);
   return Hash(patch, Hash("|", key));
}

std::optional<Bytecode> ReadShader(uint64_t key)
{
   const auto path = GetShaderPath(key);
   auto data = Read(path);
   if (!data)
      data = Read(System::Paths::GetCache() / L"Shaders" / path.filename());
   if (!data || data->empty())
      return std::nullopt;
   return Bytecode(data->begin(), data->end());
}

void WriteShader(uint64_t key, std::span<const uint8_t> bytecode)
{
   Write(GetShaderPath(key), std::string_view(reinterpret_cast<const char*>(bytecode.data()), bytecode.size()));
}

namespace {
// Reflection entries, read once: they're asked for inside the game's shader and pipeline creation calls (which the game's render
// thread may wait on), where a file open per shader would add disk I/O
std::mutex reflection_mutex;
std::optional<std::unordered_map<uint32_t, std::string>> reflections;

std::unordered_map<uint32_t, std::string>& GetReflectionsLocked()
{
   if (reflections)
      return *reflections;
   reflections.emplace();
   for (const auto& directory : {GetDirectory(), System::Paths::GetCache() / L"Shaders"})
   {
      std::error_code error;
      for (std::filesystem::directory_iterator it(directory / L"Reflection", error), end; !error && it != end; it.increment(error))
      {
         const std::wstring name = it->path().filename().wstring();
         uint32_t hash = 0;
         if (name.size() != 15 || !name.ends_with(L".json") || swscanf_s(name.c_str(), L"0x%8X.json", &hash) != 1)
            continue;
         if (std::optional<std::string> text = Read(it->path()))
            reflections->emplace(hash, std::move(*text));
      }
   }
   return *reflections;
}
} // namespace

std::optional<std::string> ReadReflection(uint32_t hash)
{
   std::scoped_lock lock(reflection_mutex);
   const auto& entries = GetReflectionsLocked();
   const auto it = entries.find(hash);
   return it != entries.end() ? std::optional<std::string>(it->second) : std::nullopt;
}

void WriteReflection(uint32_t hash, std::string_view text)
{
   {
      std::scoped_lock lock(reflection_mutex);
      GetReflectionsLocked().insert_or_assign(hash, std::string(text));
   }
   Write(GetReflectionPath(hash), text);
}

std::optional<std::string> ReadPatchIndex()
{
   if (auto index = Read(GetDirectory() / L"Patches.json"))
      return index;
   return Read(System::Paths::GetCache() / L"Shaders" / L"Patches.json");
}

void WritePatchIndex(std::string_view text)
{
   Write(GetDirectory() / L"Patches.json", text);
}
} // namespace Cache
} // namespace Shaders
} // namespace Luma
