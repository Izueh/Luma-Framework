#pragma once

#include <cstdint>

// Generic Unreal Engine 4 / 5 native developer console enabler.
// Instantiates UConsole via StaticConstructObject_Internal and assigns GEngine->GameViewport->ViewportConsole
// so UE's built-in tilde/backtick (`) console works in Shipping builds (where ALLOW_CONSOLE is compiled out).
// Approach and StaticConstructObject_Internal / ViewportConsole discovery inspired by RE-UE4SS
// (https://github.com/UE4SS-RE/RE-UE4SS, ConsoleEnablerMod & UnrealInitializer, MIT License).
namespace Luma {
namespace Engine {
namespace UE {
struct NativeConsoleConfig
{
   // Optional RVA/offset overrides (0 = auto-discover generically)
   uintptr_t gengine_rva = 0;
   uintptr_t static_construct_object_rva = 0;
   uint32_t game_viewport_offset = 0;
   uint32_t console_class_offset = 0;
   uint32_t viewport_console_offset = 0;
};

struct NativeConsoleResult
{
   bool enabled = false;
   bool already_present = false;
   bool constructed = false;
   void* viewport_console = nullptr;
};

// Registers the "Enable Console" setting (enabled by default on Test/Development builds, off on Release)
// and subscribes a change listener to toggle UE's native ViewportConsole live. Call during Game::Init().
void EnableNativeConsole(const NativeConsoleConfig& config = {});

// Returns true when the "Enable Console" setting is registered and currently enabled.
bool IsNativeConsoleEnabled();

// Constructs and attaches UE's native UConsole to GEngine->GameViewport->ViewportConsole when enabled,
// or detaches Luma's created instance when disabled. Safe from any thread; idempotent.
NativeConsoleResult ApplyNativeConsole();
} // namespace UE
} // namespace Engine
} // namespace Luma
