#pragma once

#include <cstdint>
#include <vector>

namespace Luma {
namespace Shaders {

using Bytecode = std::vector<uint8_t>;

struct Store;

// A resource a compiled shader reads from Luma: a Resources::Database entry, at a register of its stage. Known from its
// reflection (a cbuffer named like an entry); patches add theirs from their recipe.
struct Request
{
   uint32_t entry = 0;
   uint32_t slot = 0;

   friend bool operator==(const Request&, const Request&) = default;
};

struct CompiledShader
{
   Bytecode bytecode;
   std::vector<Request> requests;
};

} // namespace Shaders
} // namespace Luma
