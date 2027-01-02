#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Settings/Settings.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/Shaders.hpp"

namespace Luma {
namespace Shaders {
namespace Defines {

void Register();
std::vector<Compiler::Define> Collect();
// Presenting thread, after a build publishes.
void SetCompiled(const std::vector<Compiler::Define>& defines);
// Presenting thread: the define setting's value differs from the one the shaders were last built with (never before the first
// build)
bool IsPending(const Settings::Setting& setting);
// Presenting thread; empty before the first build or for a define the build did not have.
std::optional<std::string> GetCompiledText(std::string_view name);
// Presenting thread.
bool NeedsCompile();

// Bools become 0/1; integers keep their decimal text.
std::string GetText(const Settings::Value& value);
} // namespace Defines
} // namespace Shaders
} // namespace Luma
