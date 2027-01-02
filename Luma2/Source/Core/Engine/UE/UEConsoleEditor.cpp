#include "Engine/UE/ConsoleEditor.hpp"
#include "Engine/UE/ConsoleManager.hpp"
#include "UI/UI.hpp"
#include "Utils/Strings.hpp"

#include <charconv>
#include <cmath>
#include <format>

namespace Luma {
namespace Engine {
namespace UE {
namespace Console {
namespace {

template <typename T>
std::string Current(std::wstring_view name)
{
   if (auto value = Get<T>(name)) return std::format("{}", *value);
   return {};
}

template <typename T>
bool ApplyText(std::wstring_view name, const std::string& text)
{
   T value{};
   const auto* end = text.data() + text.size();
   const auto result = std::from_chars(text.data(), end, value);
   return result.ec == std::errc{} && result.ptr == end && std::isfinite(value) && Set(name, value);
}
} // namespace

void DrawEditor()
{
   namespace W = UI::Widgets;
   if (!W::Section("Unreal console variables", false)) return;
   static std::vector<std::wstring> names = Enumerate();
   static std::wstring selected;
   static std::string filter, input, status;
   if (W::Button("Refresh variables"))
   {
      names = Enumerate();
      selected.clear();
   }
   W::RowLabel("Filter by name");
   W::TextInput("##CVarFilter", filter);
   size_t shown = 0;
   for (const auto& name : names)
   {
      auto label = Utils::Strings::ToUtf8(std::wstring_view(name));
      if (!label.contains(filter)) continue;
      if (++shown > 20)
      {
         W::TextDim("Showing the first 20 matches. Narrow the filter to see more.");
         break;
      }
      if (W::Button(label))
      {
         selected = name;
         status.clear();
         switch (FindVariable(name).kind)
         {
         case ValueKind::Float: input = Current<float>(name); break;
         case ValueKind::Int: input = Current<int32_t>(name); break;
         case ValueKind::Bool: input = Current<bool>(name); break;
         default: input.clear(); break;
         }
      }
   }
   if (!selected.empty())
   {
      W::Text(Utils::Strings::ToUtf8(std::wstring_view(selected)));
      const auto kind = FindVariable(selected).kind;
      if (kind == ValueKind::String || kind == ValueKind::Unknown)
         W::TextDim("This console object cannot be edited.");
      else
      {
         W::RowLabel(kind == ValueKind::Bool ? "Value (true or false)" : "Value");
         W::TextInput("##CVarValue", input);
         if (W::Button("Apply value"))
         {
            const bool ok = kind == ValueKind::Bool ? ((input == "true" || input == "false") && Set(selected, input == "true")) : kind == ValueKind::Float ? ApplyText<float>(selected, input)
                                                                                                                                                           : ApplyText<int32_t>(selected, input);
            status = ok ? "Applied" : "Invalid value or unavailable variable";
         }
         if (W::Button("Restore original")) status = Restore(selected) ? "Restored" : "No saved value";
         W::TextDim(status);
      }
   }
   W::EndSection();
}
} // namespace Console
} // namespace UE
} // namespace Engine
} // namespace Luma
