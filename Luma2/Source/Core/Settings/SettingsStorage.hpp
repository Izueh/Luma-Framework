#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace Luma {
namespace Settings {

struct Setting;
struct Placement;

namespace Storage {

// A missing file is fine, values of the wrong type are skipped
bool Load(const std::filesystem::path& path);
// Applies this setting's value from the loaded document, including keys registered after startup.
void ApplySaved(const Setting& setting);
bool Save(const std::filesystem::path& path);
std::string ReadString(Placement place);
// Empty text clears only the named field, preserving unknown siblings.
void WriteString(Placement place, std::string_view text);
void Reset();
} // namespace Storage
} // namespace Settings
} // namespace Luma
