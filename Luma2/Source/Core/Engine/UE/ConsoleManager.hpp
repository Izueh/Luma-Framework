#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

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

// Thread-safe reads and writes of int32 / float console variables (updates both game-thread and render-thread shadowed slots).
std::optional<int32_t> GetInt(std::wstring_view name);
bool SetInt(std::wstring_view name, int32_t value);
std::optional<float> GetFloat(std::wstring_view name);
bool SetFloat(std::wstring_view name, float value);

using Value = std::variant<int32_t, float>;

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
};

struct ApplyResult
{
   uint32_t attempted = 0;
   uint32_t applied = 0;
};

// Applies a batch of typed console variables once IConsoleManager is initialized. Safe from any thread.
ApplyResult Apply(std::span<const CVar> cvars);
} // namespace Console
} // namespace UE
} // namespace Engine
} // namespace Luma
