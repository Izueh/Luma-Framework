#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace Luma {
namespace Engine {
namespace UE {
namespace Console {

enum class ValueKind : uint8_t
{
   Unknown,
   Bool,
   Int,
   Float,
   String,
};

struct Variable
{
   void** object_slot = nullptr; // Global holding IConsoleVariable*
   void** data_slot = nullptr; // Global holding TConsoleVariableData<T>* (ShadowedValue[2])
   ValueKind kind = ValueKind::Unknown;

   void* object = nullptr;
   void* game_value = nullptr;
   void* render_value = nullptr;

   explicit operator bool() const { return game_value || (data_slot && *data_slot); }
};

using Value = std::variant<int32_t, float, bool>;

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

struct TrackedVariable
{
   std::string name;
   Value target = int32_t(0);
   std::optional<Value> live_game_thread;
   std::optional<Value> live_render_thread;
   bool matches = false;
};

// Scans the game executable for FConsoleManager::Singleton. Once, on the first device: never from DllMain, where the code can still be packed.
void Initialize();

// Returns the live IConsoleManager*, or nullptr before Initialize or if it wasn't found. Never scans for it.
void* GetManager();

// Locates a TAutoConsoleVariable by its exact UE name (e.g. L"r.Streaming.PoolSize"). Cached after first lookup.
Variable FindVariable(std::wstring_view name);

// Reads the game-thread shadow value. Writes store separately to the game-thread and render-thread slots.
// Setting lock = true also attempts to raise the IConsoleVariable's ECVF_SetByMask priority.
// Type mismatches and string writes are rejected.
template <typename T>
   requires std::is_same_v<T, int32_t> || std::is_same_v<T, float> || std::is_same_v<T, bool>
std::optional<T> Get(std::wstring_view name);
bool Set(std::wstring_view name, Value value, bool lock = false);

bool Restore(std::wstring_view name);
std::vector<std::wstring> Enumerate();

ApplyResult Apply(std::span<const CVar> cvars);

// Returns all console variables written via Set()/Apply() along with their current live GT/RT values.
std::vector<TrackedVariable> GetTracked();
} // namespace Console
} // namespace UE
} // namespace Engine
} // namespace Luma
