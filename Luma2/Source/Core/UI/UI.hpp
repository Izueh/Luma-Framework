#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Settings/Settings.hpp"

namespace Luma {
namespace UI {
namespace Widgets {

// IDs must be unique within the current window or section.
enum class ButtonKind : uint8_t
{
   Primary,
   Secondary,
   Danger, // Asks to confirm
};

enum class Tone : uint8_t
{
   Info,
   Success,
   Warning,
   Error,
   Injected, // What Luma added, in trace
};

struct ListEntry
{
   std::string label;
   Tone tone = Tone::Info; // Info is plain text
   std::optional<std::array<float, 4>> color; // Optional explicit RGBA override (e.g. semantic trace colors)
};

struct PropertyRow
{
   std::string name;
   std::string value;
   Tone tone = Tone::Info;
};

struct TableColumn
{
   std::string_view name;
   float width = 0.f; // In pixels at the default font size, 0 to share the room left
   bool monospace = true;
};

struct TableCell
{
   std::string text;
   Tone tone = Tone::Info; // Info is plain text
   std::string tooltip;
};

using TableRow = std::vector<TableCell>;

// ---- Sections and layout ----

// True while open: draw its rows, then call EndSection().
bool Section(std::string_view label, bool default_open = true, const char* icon = nullptr);
void EndSection();
void SetNextSectionOpen(bool open);
void SubHeader(std::string_view label);
bool TreeNode(std::string_view id, std::string_view label, bool default_open = false);
// Registers a custom icon for a category name
void RegisterCategoryIcon(std::string_view category, const char* icon);
void BeginFlexLayout(std::string_view id);
void BeginFlexItem(float weight = 0.f);
float GetFlexHeight(float min_height = 0.f);
void EndFlexItem();
void EndFlexLayout();

// ---- Properties, prose and links ----

void Property(std::string_view name, std::string_view value);
void Caption(std::string_view text);
void Paragraph(std::string_view text);
void ListItem(std::string_view text);
float GetLinkWidth(std::string_view label, std::string_view url);
bool Link(std::string_view label, std::string_view url);
void SourceFileButton(const std::filesystem::path& path);
// Lays the next item out on the same line if `width` still fits, otherwise on the next one. Returns the item's width.
float WrapSameLine(float line_used, float width);

// ---- Settings rows and input controls ----

void RowLabel(std::string_view label, std::string_view tooltip = {}, bool emphasized = false);
// One registry setting: label, the control for its type, a reset icon, a badge for what a change triggers. Sliders and text apply when the edit ends unless the setting is live. True if the value changed.
bool SettingRow(const Settings::Setting& setting);
bool Toggle(std::string_view id, bool& value);
bool Slider(std::string_view id, float& value, float min, float max, std::string_view format = "%.3f", bool clamp = true);
bool Slider(std::string_view id, int32_t& value, int32_t min, int32_t max, std::string_view format = "%d", bool clamp = true);
// An option with a reason in `disabled_reasons` (by index) can't be picked, and its tooltip says why
bool Combo(std::string_view id, int32_t& index, std::span<const std::string_view> labels, std::span<const std::optional<std::string>> disabled_reasons = {});
// A slider labeled with the active option for up to MAX_ENUM_SLIDER_OPTIONS options, a Combo above. `width` 0 sizes it to the widest label.
bool EnumSelector(std::string_view id, int32_t& index, std::span<const std::string_view> labels, float width = 0.f,
   std::span<const std::optional<std::string>> disabled_reasons = {});
inline constexpr size_t MAX_ENUM_SLIDER_OPTIONS = 4;
bool FilterChip(std::string_view label, bool& value, std::string_view tooltip = {});
void Tag(std::string_view text, Tone tone, std::string_view tooltip = {});
bool Banner(Tone tone, std::string_view text, std::string_view action = {}, std::string_view action_tooltip = {});
bool KeyBind(std::string_view id, uint32_t& key);
bool TextInput(std::string_view id, std::string& text);
bool Button(std::string_view label, ButtonKind kind = ButtonKind::Secondary, std::string_view tooltip = {});
bool IconButton(const char* icon, std::string_view tooltip);
void ProgressBar(float fraction, std::string_view label = {});

// ---- Lists, grids and tables ----

// A list on the left (draggable width), the selected entry's detail on the right drawn by `detail`. `selected` indexes `entries` (out of range: none), `height` 0 uses the room left. `visible` replaces the built-in text filter. `row_action` draws a right-aligned action on each row.
void ListDetail(std::string_view id, std::span<const ListEntry> entries, size_t& selected, const std::function<void(size_t index)>& detail,
   float height = 0.f, const std::function<bool(size_t index)>& visible = {}, const std::function<void(size_t index)>& row_action = {});

void PropertyGrid(std::string_view id, std::span<const PropertyRow> rows);

void DataTable(std::string_view id, std::span<const TableColumn> columns, std::span<const TableRow> rows, float max_height = 0.f);

// ---- Text, code and chips ----

void HashChip(uint32_t hash, ShaderStage stage, std::string_view name = {});
void Code(std::string_view text);
void Text(std::string_view text, Tone tone = Tone::Info);
void TextDim(std::string_view text);
void TextEllipsis(std::string_view text, float max_width = 0.f, Tone tone = Tone::Info, std::string_view tooltip = {});
void Tooltip(std::string_view text);
} // namespace Widgets
} // namespace UI
} // namespace Luma
