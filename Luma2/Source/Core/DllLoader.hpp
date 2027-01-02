#pragma once

#include <Windows.h>

namespace Luma {
namespace Loader {

// Called by Attach before the game can look up Luma's exports. Set it from a static initializer.
void SetPrepareExports(void (*prepare)());
// From DllMain, under the loader lock. Last, loads ReShade if it's next to Luma (ReShade::Load).
void Attach(HMODULE module);
// From DllMain, under the loader lock (Startup::Unload). Nothing at process exit.
void Detach(bool is_process_terminating);
} // namespace Loader
} // namespace Luma
