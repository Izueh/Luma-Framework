#include "Shaders/ShaderFiles.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cwctype>
#include <format>
#include <mutex>
#include <system_error>
#include <unordered_set>

#include "Utils/Debug.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Shaders {
namespace Files {
namespace {

constexpr std::string_view EXTENSION = ".hlsl";
constexpr std::string_view LUMA_PREFIX = "Luma_";
constexpr std::string_view REDIRECTED_HASH = "########";
constexpr size_t HASH_LENGTH = 8;

bool IsValidTarget(std::string_view target)
{
   const size_t first = target.find('_');
   if (first == std::string_view::npos)
      return false;
   const size_t second = target.find('_', first + 1);
   if (second == std::string_view::npos || target.find('_', second + 1) != std::string_view::npos)
      return false;
   const std::string_view stage = target.substr(0, first);
   const std::string_view major = target.substr(first + 1, second - first - 1);
   const std::string_view minor = target.substr(second + 1);
   if (major.empty() || minor.empty())
      return false;
   const auto is_digits = [](std::string_view text) {
      return std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
   };
   if (!is_digits(major) || !is_digits(minor))
      return false;
   constexpr std::string_view STAGES[] = {"vs", "hs", "ds", "gs", "ps", "cs", "ms", "as", "lib"};
   return std::ranges::contains(STAGES, stage);
}

// Written while Init runs, read without a lock after
std::vector<Redirect> redirects;
std::mutex customs_mutex;
std::vector<std::pair<std::string, Declaration>> customs;

std::optional<uint32_t> ParseHash(std::string_view text)
{
   uint32_t value = 0;
   const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
   if (error != std::errc())
      return std::nullopt;
   return value;
}

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix)
{
   return text.size() >= prefix.size() &&
      std::ranges::equal(text.substr(0, prefix.size()), prefix, [](char a, char b) { return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); });
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
   return a.size() == b.size() && StartsWithIgnoreCase(a, b);
}

} // namespace

void AddRedirect(std::string_view name, std::span<const uint32_t> hashes)
{
   redirects.push_back({name, hashes});
}

void AddCustom(const CustomShader& shader)
{
   ASSERT_ONCE_MSG(IsValidTarget(shader.target), "A custom shader's target is a shader model, like \"ps_5_0\"");
   Declaration declaration = {.name = std::string(shader.name), .target = std::string(shader.target), .entry = std::string(shader.entry)};
   for (const auto& [name, value] : shader.defines)
      declaration.defines.emplace_back(name, value);
   File file{.path = std::string(shader.file), .kind = Kind::Custom};
   {
      std::scoped_lock lock(customs_mutex);
      if (std::ranges::any_of(customs, [&](const auto& item) { return item.second.name == declaration.name; }))
         return;
      customs.emplace_back(file.path, declaration);
   }
   file.declarations.push_back(std::move(declaration));
   RegisterCustom(std::move(file));
}

std::optional<File> Parse(std::string_view path, std::span<const Redirect> declared)
{
   if (StartsWithIgnoreCase(path, "Includes/") || !path.ends_with(EXTENSION))
      return std::nullopt;
   const size_t slash = path.rfind('/');
   std::string_view name = path.substr(slash == std::string_view::npos ? 0 : slash + 1);
   name.remove_suffix(EXTENSION.size());
   const bool has_hash = name.find("0x") != std::string_view::npos;
   const bool is_luma = name.starts_with(LUMA_PREFIX);
   ASSERT_ONCE_MSG(!is_luma || !has_hash, "Luma's own shaders start with \"Luma_\" and have no hash, a replacement doesn't start with it");

   File file = {.path = std::string(path), .name = std::string(name)};
   if (StartsWithIgnoreCase(path, "Core/") || (is_luma && !has_hash))
   {
      file.kind = Kind::Custom;
      // "Luma_Name.ps_5_0.hlsl" is the program "Name". The samples are there to be copied, not compiled.
      const size_t target_dot = name.rfind('.');
      if (is_luma && !StartsWithIgnoreCase(path, "Core/Samples/") && target_dot != std::string_view::npos && target_dot > LUMA_PREFIX.size() && IsValidTarget(name.substr(target_dot + 1)))
         file.declarations.push_back({.name = std::string(name.substr(LUMA_PREFIX.size(), target_dot - LUMA_PREFIX.size())), .target = std::string(name.substr(target_dot + 1))});
      return file;
   }
   // A name before the hash, the hash, a dot and the target ("_0x12345678.ps_5_0" or ".lib_6_6")
   const size_t dot = name.rfind('.');
   if (!has_hash || dot == std::string_view::npos)
      return std::nullopt;
   const std::string_view target = name.substr(dot + 1);
   if (!IsValidTarget(target) || dot < 2 + HASH_LENGTH)
      return std::nullopt;
   ASSERT_ONCE_MSG(dot > 2 + HASH_LENGTH, "A replacement has a name before its hash, to tell it from a dumped shader");
   file.target = std::string(target);
   const size_t first_hash = name.find("0x");
   for (size_t position = first_hash; position != std::string_view::npos; position = name.find("0x", position + 1))
   {
      const std::string_view text = name.substr(position + 2, HASH_LENGTH);
      if (text != REDIRECTED_HASH)
      {
         if (const std::optional<uint32_t> value = ParseHash(text))
            file.hashes.push_back({*value, std::string(text)});
         continue;
      }
      // The hashes the game listed for the name before the first hash
      std::string_view redirected_name = name.substr(0, first_hash);
      if (redirected_name.ends_with('_'))
         redirected_name.remove_suffix(1);
      for (const Redirect& redirect : declared)
      {
         if (redirect.name != redirected_name)
            continue;
         for (const uint32_t hash : redirect.hashes)
            file.hashes.push_back({hash, std::format("{:08X}", hash)});
      }
   }
   return file;
}

std::vector<File> Scan(std::span<const std::filesystem::path> roots, std::vector<std::string>* overridden)
{
   std::vector<File> files;
   std::unordered_set<std::wstring> seen;
   for (const std::filesystem::path& root : roots)
   {
      std::error_code error;
      for (std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error))
      {
         const auto relative_path = it->path().lexically_relative(root);
         if (it.depth() == 0 && it->is_directory(error) &&
            (_wcsicmp(relative_path.c_str(), L"Cache") == 0 || _wcsicmp(relative_path.c_str(), L"Dump") == 0))
         {
            it.disable_recursion_pending();
            continue;
         }
         if (!it->is_regular_file(error))
            continue;
         std::wstring relative = relative_path.generic_wstring();
         std::wstring key = relative;
         std::ranges::transform(key, key.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
         if (!seen.insert(std::move(key)).second)
         {
            if (overridden)
               overridden->push_back(Utils::Strings::ToUtf8(std::wstring_view(relative)));
            continue;
         }
         std::optional<File> file = Parse(Utils::Strings::ToUtf8(std::wstring_view(relative)), redirects);
         if (!file || file->kind == Kind::Custom)
         {
            const auto path = Utils::Strings::ToUtf8(std::wstring_view(relative));
            std::scoped_lock lock(customs_mutex);
            for (const auto& [custom_path, declaration] : customs)
            {
               if (!EqualsIgnoreCase(custom_path, path))
                  continue;
               if (!file)
                  file = File{.path = path, .kind = Kind::Custom};
               file->declarations.push_back(declaration);
            }
         }
         if (file)
            files.push_back(std::move(*file));
      }
   }
   std::ranges::sort(files, {}, &File::path);
   return files;
}
} // namespace Files
} // namespace Shaders
} // namespace Luma
