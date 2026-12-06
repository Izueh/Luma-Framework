#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

// Generic Unreal Engine 4 IConsoleManager and TAutoConsoleVariable locator.
// Finds FConsoleManager::Singleton and individual console variables by scanning the game executable's UTF-16LE cvar registration sites
// (no hardcoded RVAs, compatible across UE 4.16-4.27). Reads and writes TConsoleVariableData's game-thread and render-thread shadowed
// values directly so calls are safe from any thread (including the presenting/RHI thread).
namespace Luma {
namespace Engine {
namespace UE {
namespace Console {
enum class ValueKind : uint8_t
{
   Unknown,
   Int,
   Float,
   String,
};

struct Variable
{
   void** object_slot = nullptr; // Global holding IConsoleVariable*
   void** data_slot = nullptr; // Global holding TConsoleVariableData<T>* (ShadowedValue[2])
   ValueKind kind = ValueKind::Unknown;

   explicit operator bool() const { return data_slot != nullptr && *data_slot != nullptr; }
};

// Scans the game executable (once) for FConsoleManager::Singleton. Returns the live IConsoleManager* or nullptr if not a UE4 binary
// or not yet initialized.
void* GetManager();

// Locates a TAutoConsoleVariable by its exact UE name (e.g. L"r.Streaming.PoolSize"). Cached after first lookup.
Variable FindVariable(std::wstring_view name);

using Value = std::variant<int32_t, float>;

// Thread-safe reads and writes of int32 / float console variables (writes update both the game-thread and render-thread shadowed
// slots). Setting lock = true raises the IConsoleVariable's ECVF_SetByMask priority so UE updates do not overwrite the value.
// The type is the variable's own: UE stores either in the same 32 bits, a mismatch reads the bits as the other type.
template <typename T>
   requires std::is_same_v<T, int32_t> || std::is_same_v<T, float>
std::optional<T> Get(std::wstring_view name);
bool Set(std::wstring_view name, Value value, bool lock = false);

enum class ApplyMode : uint8_t
{
   Set,
   AtLeast,
   AtMost,
};

struct CVar
{
   std::wstring_view name;
   Value value = int32_t(0);
   ApplyMode mode = ApplyMode::Set;
   bool lock = false;
};

struct ApplyResult
{
   uint32_t attempted = 0;
   uint32_t applied = 0;
};

// Applies a batch of typed console variables once IConsoleManager is initialized. Safe from any thread.
ApplyResult Apply(std::span<const CVar> cvars);

struct TrackedVariable
{
   std::string name;
   Value target = int32_t(0);
   std::optional<Value> live_game_thread;
   std::optional<Value> live_render_thread;
   bool matches = false;
};

// Returns all console variables written via Set()/Apply() along with their current live GT/RT values.
std::vector<TrackedVariable> GetTracked();
} // namespace Console
} // namespace UE
} // namespace Engine
} // namespace Luma
