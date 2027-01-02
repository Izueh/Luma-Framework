#pragma once

#include <atomic>
#include <bitset>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Common/Api.hpp"
#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderVariants.hpp"

namespace Luma {
namespace Shaders {
namespace Database {

// Declared space0 register masks populated in all builds so runtime lookups skip undeclared/stale slots.
struct DeclaredSlots
{
   static constexpr uint32_t SRV_COUNT = 128;
   static constexpr uint32_t UAV_COUNT = 64;
   static constexpr uint32_t CBV_COUNT = 16;

   std::bitset<SRV_COUNT> srvs;
   std::bitset<UAV_COUNT> uavs;
   std::bitset<CBV_COUNT> cbvs;
   bool found = false;
   // True when the shader declares an unbounded/overflowing range or bindless heap indexing for that class.
   bool any_srv = false;
   bool any_uav = false;
   bool any_cbv = false;

   bool HasSRV(uint32_t slot) const { return !found || any_srv || (slot < SRV_COUNT && srvs.test(slot)); }

   bool HasUAV(uint32_t slot) const { return !found || any_uav || (slot < UAV_COUNT && uavs.test(slot)); }

   bool HasCBV(uint32_t slot) const { return !found || any_cbv || (slot < CBV_COUNT && cbvs.test(slot)); }
};

#if DEVELOPMENT
// The slots a shader uses, from its reflection data, else from its disassembly. All of them when neither
// tells (`found` false).
struct Reflection
{
   std::bitset<14> constant_buffers;
   std::bitset<16> samplers;
   std::bitset<128> shader_resources;
   std::bitset<64> unordered_access;
   std::bitset<8> render_targets;
   bool found = false;
   // Empty for stripped shaders
   std::vector<Compiler::ConstantBuffer> constant_buffer_layouts;
};
#endif

struct Shader
{
   uint32_t hash = 0;
   ShaderStage stage = ShaderStage::Pixel;
   std::string target; // "ps_5_0", empty if the bytecode doesn't say
   DeclaredSlots declared;
#if DEVELOPMENT
   // What a replacement must link like (Signatures::Check)
   Container::Signature signature;
   // The registers it declares, in every space (trace reads them; Luma's space is checked against them)
   Container::Bindings bindings;
#endif
   uint32_t size = 0;
   std::string_view name; // SetDebugName
   bool draw_callback = false; // A game's or the engine's on_shader_draw named it
   std::atomic<uint32_t> objects = 0;
   // Kept for dumping (Development and Test builds) and patching (Shaders::Patching, which patches again after a change)
   Bytecode bytecode;
#if DEVELOPMENT
   Reflection reflection;
   // The trace's per shader actions: the variant (or the original) its binds take until cleared, its draws don't run, or draw purple
   std::atomic<Variants::Choice> forced_variant = Variants::Choice::Auto;
   std::atomic<bool> skip_draws = false;
   std::atomic<bool> draw_purple = false;
#endif
};

// The dump setting (Development and Test builds)
void Register();
// Empty when the game did not name this shader.
std::string_view GetName(uint32_t hash);
// Any thread: the trace's name for a shader, kept for the session. An empty one clears it.
void SetCustomName(uint32_t hash, std::string name);
// Any thread: the hashes' replacement file names before the hash ("SSR_PS" for "SSR_PS_0x5BF506F3.ps_5_0.hlsl"), replacing the last ones
void SetFileNames(std::unordered_map<uint32_t, std::string> by_hash);
// Any thread: the custom name if set, else the game's (GetName), else its replacement file's (SetFileNames)
std::string GetDisplayName(uint32_t hash);
// Any thread; null if unseen. Shader records are retained for process lifetime.
Shader* Find(uint32_t hash);
// Any thread: adds `shader` unless another thread added its hash first, and returns the one kept
Shader& Add(std::unique_ptr<Shader> shader);
// Any thread: the shader of `bytecode`, added (and reflected in Development) the first time its hash is seen, and patched for the
// device of `store` the first time it creates it. Each API attaches its objects to it.
Shader& Track(Store* store, ShaderStage stage, std::span<const uint8_t> bytecode);
// Any thread.
std::vector<const Shader*> GetShaders();

#if DEVELOPMENT || TEST
// Presenting thread: dumps the shaders created since the last present to Luma/Shaders/Dump, once each, on the job queue
void QueueDumps();
// Writes "0x<hash>.<target>.cso" to Luma/Shaders/Dump now, and returns its path. Empty if it couldn't.
std::filesystem::path Dump(const Shader& shader);
#endif
} // namespace Database
} // namespace Shaders
} // namespace Luma
