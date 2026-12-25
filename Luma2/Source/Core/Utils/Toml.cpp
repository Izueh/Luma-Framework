#include "Utils/Toml.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

#include <glaze/toml.hpp>

#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Utils {
namespace Toml {
namespace {

bool IsBareKey(std::string_view key)
{
   if (key.empty())
      return false;
   for (const char c : key)
   {
      if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
         return false;
   }
   return true;
}

std::string FormatKey(std::string_view key)
{
   if (IsBareKey(key))
      return std::string(key);
   return glz::write_toml(std::string(key)).value_or("\"\"");
}

// Sections are written here: glaze writes maps as inline tables, which are hard to edit
void WriteTable(std::string& text, const std::string& path, const Table& table)
{
   for (const auto& [key, value] : table)
   {
      if (!value.is_object())
         text += std::format("{} = {}\n", FormatKey(key), glz::write_toml(value).value_or(""));
   }
   for (const auto& [key, value] : table)
   {
      if (!value.is_object())
         continue;
      const Table& child_table = value.get_object();
      const std::string child_path = path.empty() ? FormatKey(key) : std::format("{}.{}", path, FormatKey(key));
      const bool has_direct_values = child_table.empty() ||
         std::ranges::any_of(child_table, [](const auto& entry) { return !entry.second.is_object(); });
      if (has_direct_values)
      {
         if (!text.empty())
            text += '\n';
         text += std::format("[{}]\n", child_path);
      }
      WriteTable(text, child_path, child_table);
   }
}
} // namespace

std::expected<Table, std::string> Read(std::string_view text)
{
   // As a map: glaze 9.1's schema-less root rejects documents that start with a "[table]" header
   Table result;
   const glz::error_ctx read_error = glz::read_toml(result, text);
   if (read_error)
      return std::unexpected(glz::format_error(read_error, text));
   return result;
}

std::string Write(const Table& document)
{
   std::string text;
   WriteTable(text, {}, document);
   return text;
}

bool Load(const std::filesystem::path& path, Table& document)
{
   std::error_code exists_error;
   if (!std::filesystem::exists(path, exists_error))
   {
      document = {};
      return true;
   }
   std::ifstream file(path, std::ios::binary);
   if (!file)
   {
      Log::Error("Toml: failed to open {}", Strings::ToUtf8(path));
      return false;
   }
   std::stringstream text;
   text << file.rdbuf();
   std::expected<Table, std::string> parsed = Read(text.str());
   if (!parsed)
   {
      Log::Error("Toml: failed to parse {}:\n{}", Strings::ToUtf8(path), parsed.error());
      return false;
   }
   document = std::move(*parsed);
   return true;
}

bool Save(const std::filesystem::path& path, const Table& document)
{
   std::ofstream file(path, std::ios::binary | std::ios::trunc);
   if (!file)
   {
      Log::Error("Toml: failed to write {}", Strings::ToUtf8(path));
      return false;
   }
   file << Write(document);
   return bool(file);
}
} // namespace Toml
} // namespace Utils
} // namespace Luma
