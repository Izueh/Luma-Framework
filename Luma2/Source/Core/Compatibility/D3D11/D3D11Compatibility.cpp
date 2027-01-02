#include "Compatibility/CompatibilityInternal.hpp"

#include <d3d11.h>

#include "Hooks/HookScope.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/ResourceMirrors.hpp"

namespace Luma {
namespace Compatibility {
namespace D3D11 {

void* FindMirrorResource(void* resource)
{
   if (!resource || !Resources::Mirrors::IsSwapping())
      return nullptr;
   Hooks::Scope::Guard scope;
   return Resources::Mirrors::FindMirror(static_cast<ID3D11Resource*>(resource));
}
} // namespace D3D11
} // namespace Compatibility
} // namespace Luma
