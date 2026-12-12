#pragma once

#include <Windows.h>
#include <dxgi.h>

namespace Luma {
namespace Compatibility {
namespace FidelityFX {
namespace Spoofing {
bool Init(IDXGIAdapter* adapter);

struct Scope
{
   // RDNA3 spoofing lets FidelityFX offer FSR 4 INT8 on non-AMD GPUs.
   // A null module keeps the adapter queries unmodified.
   explicit Scope(HMODULE ffx_module);
   ~Scope();

   Scope(const Scope&) = delete;
   Scope& operator=(const Scope&) = delete;

private:
   bool active = false;
};
} // namespace Spoofing
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
