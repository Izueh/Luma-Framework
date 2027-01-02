#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Shaders/Shaders.hpp"

namespace Luma {
namespace Shaders {
namespace Files {

enum class Kind : uint8_t
{
   // "Name_0x12345678.ps_5_0.hlsl": replaces the game shaders of its hashes
   Replacement,
   // "Luma_Name.ps_5_0.hlsl" (or any file under Core/): Luma's own shaders, the programs found by name or registered with AddCustom
   Custom,
};

struct Hash
{
   uint32_t value = 0;
   // Compiling for this hash defines "_<text>", with the 8 characters after "0x" as written
   std::string text;

   friend bool operator==(const Hash&, const Hash&) = default;
};

// A program of one of Luma's files: the "Luma_Name.ps_5_0.hlsl" one, or those registered with AddCustom
struct Declaration
{
   std::string name;
   std::string target; // "ps_5_0"
   std::string entry = "main";
   std::vector<std::pair<std::string, std::string>> defines;

   friend bool operator==(const Declaration&, const Declaration&) = default;
};

struct File
{
   std::string path; // From the Shaders root, '/' separated
   Kind kind = Kind::Replacement;
   std::string name; // Without ".hlsl": "Luma_Copy_PS.ps_5_0", "Output_HDR_0x########.ps_5_0"
   std::string target; // Replacements: "ps_5_0", from the name
   std::vector<Hash> hashes; // Replacements
   std::vector<Declaration> declarations; // Custom: none for a file without programs (an include, a sample)
};

// Internal registration and compilation are serialized with Start.
void RegisterCustom(File file);

struct Redirect
{
   std::string_view name;
   std::span<const uint32_t> hashes;
};

// What `path` (from the Shaders root) is. A "0x########" hash stands for the `redirects` of the name before it.
std::optional<File> Parse(std::string_view path, std::span<const Redirect> redirects);
// Earlier roots override later ones; reports overridden paths. Includes/ files are not compiled on their own.
std::vector<File> Scan(std::span<const std::filesystem::path> roots, std::vector<std::string>* overridden = nullptr);
} // namespace Files
} // namespace Shaders
} // namespace Luma
