#include "Compat/Middleware/D3D11/D3D11Middleware.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include "Hooks/HookScope.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/ResourceMirrors.hpp"

namespace Luma {
namespace Compat {
namespace Middleware {
namespace D3D11 {
void* FindMirrorResource(void* resource)
{
   if (!resource || !Resources::Mirrors::IsSwapping())
      return nullptr;
   Hooks::Scope::Guard scope;
   return Resources::Mirrors::FindMirror(static_cast<ID3D11Resource*>(resource));
}

void* TryFindMirrorFromUnknown(void* unknown)
{
   if (!unknown || !Resources::Mirrors::IsSwapping())
      return nullptr;
   Hooks::Scope::Guard scope;
   Microsoft::WRL::ComPtr<ID3D11Resource> resource;
   if (FAILED(static_cast<IUnknown*>(unknown)->QueryInterface(IID_PPV_ARGS(&resource))))
      return nullptr;
   return Resources::Mirrors::FindMirror(resource.Get());
}
} // namespace D3D11
} // namespace Middleware
} // namespace Compat
} // namespace Luma
