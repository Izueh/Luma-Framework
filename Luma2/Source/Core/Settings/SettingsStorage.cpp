#include "Settings/SettingsStorage.hpp"

#include <optional>
#include <string>
#include <string_view>

#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Log/Log.hpp"
#include "Utils/Toml.hpp"

namespace Luma {
namespace Settings {
namespace Storage {
namespace {
using Utils::Toml::Table;
using TomlValue = Utils::Toml::Value;

// The last loaded file, so unknown keys survive a save
Table document;

// Integers are accepted where floats are expected ("value = 1")
std::optional<double> ReadNumber(const TomlValue& node)
{
   if (const int64_t* integer = std::get_if<int64_t>(&node.data))
      return double(*integer);
   if (const double* number = std::get_if<double>(&node.data))
      return *number;
   return std::nullopt;
}

std::optional<Value> ReadValue(const Setting& setting, const TomlValue& node)
{
   return std::visit([&](const auto& default_value) -> std::optional<Value> {
      using T = std::decay_t<decltype(default_value)>;
      if constexpr (std::is_same_v<T, bool>)
      {
         if (const bool* value = std::get_if<bool>(&node.data))
            return Value(*value);
      }
      else if constexpr (std::is_same_v<T, int32_t>)
      {
         if (const int64_t* value = std::get_if<int64_t>(&node.data))
            return Value(static_cast<int32_t>(*value));
      }
      else if constexpr (std::is_same_v<T, float>)
      {
         if (const std::optional<double> value = ReadNumber(node))
            return Value(static_cast<float>(*value));
      }
      else if constexpr (std::is_same_v<T, std::string>)
      {
         if (const std::string* value = std::get_if<std::string>(&node.data))
            return Value(*value);
      }
      else if constexpr (std::is_same_v<T, Key>)
      {
         if (const int64_t* value = std::get_if<int64_t>(&node.data))
            return Value(Key{static_cast<uint32_t>(*value)});
      }
      else if constexpr (std::is_same_v<T, EnumIndex>)
      {
         // Stored by label, indices are accepted too
         if (const std::string* label = std::get_if<std::string>(&node.data))
         {
            for (size_t i = 0; i < setting.enum_labels.size(); i++)
            {
               if (setting.enum_labels[i] == *label)
                  return Value(EnumIndex{static_cast<int32_t>(i)});
            }
         }
         else if (const int64_t* index = std::get_if<int64_t>(&node.data))
         {
            return Value(EnumIndex{static_cast<int32_t>(*index)});
         }
      }
      return std::nullopt;
   },
      setting.default_value);
}

TomlValue WriteValue(const Setting& setting, const Value& value)
{
   return std::visit([&](const auto& typed_value) -> TomlValue {
      using T = std::decay_t<decltype(typed_value)>;
      TomlValue result;
      if constexpr (std::is_same_v<T, bool>)
         result.data = typed_value;
      else if constexpr (std::is_same_v<T, int32_t>)
         result.data = int64_t(typed_value);
      else if constexpr (std::is_same_v<T, float>)
         result.data = double(typed_value);
      else if constexpr (std::is_same_v<T, std::string>)
         result.data = typed_value;
      else if constexpr (std::is_same_v<T, Key>)
         result.data = int64_t(typed_value.code);
      else if constexpr (std::is_same_v<T, EnumIndex>)
      {
         if (typed_value.value >= 0 && static_cast<size_t>(typed_value.value) < setting.enum_labels.size())
            result.data = std::string(setting.enum_labels[typed_value.value]);
         else
            result.data = int64_t(typed_value.value);
      }
      return result;
   },
      value);
}

const TomlValue* FindNode(Placement place)
{
   const Table* table = &document;
   for (const std::string_view name : place.tables)
   {
      const auto it = table->find(name);
      if (it == table->end() || !it->second.is_object())
         return nullptr;
      table = &it->second.get_object();
   }
   const auto node = table->find(place.leaf);
   return node != table->end() ? &node->second : nullptr;
}

TomlValue& GetNode(Placement place)
{
   Table* table = &document;
   for (const std::string_view name : place.tables)
   {
      TomlValue& child = (*table)[std::string(name)];
      if (!child.is_object())
         child.data = Table{};
      table = &child.get_object();
   }
   return (*table)[std::string(place.leaf)];
}
} // namespace

bool Load(const std::filesystem::path& path)
{
   Table loaded;
   if (!Utils::Toml::Load(path, loaded))
      return false;
   document = std::move(loaded);

   ForEach([](const Setting& setting, const Value&) { ApplySaved(setting); });
   return true;
}

void ApplySaved(const Setting& setting)
{
   const Setting* registered = Find(setting.key);
   if (!registered)
      return;
   const TomlValue* node = FindNode(*registered->placement);
   if (!node)
      return;
   if (const std::optional<Value> value = ReadValue(*registered, *node))
      Set(setting.key, *value);
   else
      Log::Warning("Settings: ignoring \"{}\", it has the wrong type", setting.key);
}

bool Save(const std::filesystem::path& path)
{
   ForEach([](const Setting& setting, const Value& value) {
      GetNode(*setting.placement) = WriteValue(setting, setting.save_value ? setting.save_value(setting, value) : value);
   });
   return Utils::Toml::Save(path, document);
}

std::string ReadString(Placement place)
{
   if (const TomlValue* value = FindNode(place))
      if (const auto* text = std::get_if<std::string>(&value->data))
         return *text;
   return {};
}

void WriteString(Placement place, std::string_view text)
{
   if (!text.empty())
   {
      GetNode(place).data = std::string(text);
      return;
   }

   Table* table = &document;
   Table* parent = nullptr;
   for (const auto name : place.tables)
   {
      const auto it = table->find(name);
      if (it == table->end() || !it->second.is_object())
         return;
      parent = table;
      table = &it->second.get_object();
   }
   if (table->erase(std::string(place.leaf)) && parent && table->empty())
      parent->erase(std::string(place.tables.back()));
}

void Reset()
{
   document = {};
}
} // namespace Storage
} // namespace Settings
} // namespace Luma
