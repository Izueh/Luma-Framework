#pragma once

namespace Luma {
namespace Startup {

// Graphics entry points wait for startup to finish. Loader callbacks must never wait on another initializer.
void Initialize();
void InitializeFromLoader();
bool CanProcessModuleLoads();
bool IsInitialized();
// DllMain's DLL_PROCESS_DETACH for a FreeLibrary of a Luma that never initialized (never process exit): unhooks without waiting for any thread
void Unload();
} // namespace Startup
} // namespace Luma
