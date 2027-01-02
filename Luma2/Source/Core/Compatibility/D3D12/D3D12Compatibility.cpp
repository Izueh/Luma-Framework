#include "Compatibility/CompatibilityInternal.hpp"

#include <d3d12.h>

#include "Hooks/HookScope.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/ResourceMirrors.hpp"

namespace Luma {
namespace Compatibility {
namespace D3D12 {

void* FindMirrorResource(void* resource)
{
   if (!resource || !Resources::Mirrors::IsSwapping())
      return nullptr;
   Hooks::Scope::Guard scope;
   return Resources::Mirrors::FindMirror(static_cast<ID3D12Resource*>(resource));
}
} // namespace D3D12
} // namespace Compatibility
} // namespace Luma
