#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <guiddef.h>

#include "Shaders/ShaderTypes.hpp"

namespace Luma {
namespace Shaders {
namespace Compiler {

struct DxcStatus
{
   bool loaded = false;
   bool signer_loaded = false;
   std::string path;
   uint64_t version = 0;
};

struct Define
{
   std::string name;
   std::string value;

   friend bool operator==(const Define&, const Define&) = default;
};

struct Preprocessed
{
   std::string text;
   std::string messages;
   bool failed = false;
   std::vector<std::filesystem::path> dependencies;
};

struct Compiled
{
   Bytecode bytecode;
   std::string messages;
   bool failed = false;
};

struct Binding
{
   std::string name;
   uint32_t slot = 0;
   uint32_t space = 0;
};

#if DEVELOPMENT
struct Variable
{
   enum class Kind : uint8_t
   {
      Float,
      Int,
      Uint,
      Bool,
      Other, // Shown as raw words
   };

   std::string name; // Struct members flattened ("a.b")
   std::string type; // "float4"
   uint32_t offset = 0;
   uint32_t size = 0;
   Kind kind = Kind::Other;
   uint32_t rows = 1;
   uint32_t columns = 1;
   uint32_t elements = 0; // Of an array, 0 otherwise
   bool column_major = false; // A matrix stored by columns, each in its own register
};

struct ConstantBuffer
{
   std::string name;
   uint32_t slot = 0;
   uint32_t size = 0;
   std::vector<Variable> variables;
};
#endif

bool IsDxilTarget(std::string_view target);
bool IsSignedDxil(std::span<const uint8_t> bytecode);
std::expected<Bytecode, std::string> SignDxil(std::span<const uint8_t> bytecode);
DxcStatus GetDxcStatus();

Preprocessed Preprocess(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target = {});
Compiled Compile(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target,
   std::string_view entry);

// D3DReflect: `iid` is the API's reflection interface. False if FXC isn't there or the bytecode has no reflection data.
bool Reflect(std::span<const uint8_t> bytecode, REFIID iid, void** reflector);
bool ReflectDxil(std::span<const uint8_t> bytecode, REFIID iid, void** reflector);
std::optional<std::string> Disassemble(std::span<const uint8_t> bytecode);

// The cbuffers DXBC or DXIL bytecode declares (the ones it reads: the compiler drops the others), by name. Empty when stripped.
std::vector<Binding> ReflectConstantBufferBindings(std::span<const uint8_t> bytecode);
std::vector<Binding> ReflectTextureBindings(std::span<const uint8_t> bytecode);

#if DEVELOPMENT
// The cbuffers of DXBC bytecode, from its reflection data: empty when it was stripped
std::vector<ConstantBuffer> ReflectConstantBuffers(std::span<const uint8_t> bytecode);
#endif
} // namespace Compiler
} // namespace Shaders
} // namespace Luma
