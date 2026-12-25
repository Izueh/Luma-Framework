#pragma once

#include <filesystem>
#include <span>
#include <string_view>

namespace Luma {
namespace System {
namespace Paths {

// Creates the Luma folder. Before the log opens, under the loader lock.
void Initialize();
// After Game::Init, using the game's resource folder name in the repository
void ResolveRoots(std::string_view game_folder = {});

const std::filesystem::path& GetRoot();
std::filesystem::path GetConfig();
std::filesystem::path GetLog();
// Non-shader cache, including the D3D12 pipeline library.
std::filesystem::path GetCache();
// Non-shader diagnostics.
std::filesystem::path GetDump();
std::filesystem::path GetShaderCache();
std::filesystem::path GetShaderDump();
// SDK files shipped by Luma, with an upgrade fallback beside the proxy or in the old provider folder.
std::filesystem::path GetRuntimeDirectory(std::wstring_view component, std::wstring_view library, std::wstring_view legacy_directory = {});

// In lookup order: a name in the game's root wins over the same one in Global's
std::span<const std::filesystem::path> GetShaderRoots();
std::span<const std::filesystem::path> GetTextureRoots();
// The game's only
std::filesystem::path GetRecipes();
std::filesystem::path GetGlobalRecipes();
// The first root holding `relative` ("Includes/Color/Color.hlsl"), empty if none does
std::filesystem::path Find(std::span<const std::filesystem::path> roots, const std::filesystem::path& relative);
} // namespace Paths
} // namespace System
} // namespace Luma
