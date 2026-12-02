#include "Compat/Middleware/D3D12/D3D12Middleware.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include "Hooks/HookScope.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/ResourceMirrors.hpp"

namespace Luma {
namespace Compat {
namespace Middleware {
namespace D3D12 {
void* FindMirrorResource(void* resource)
{
   if (!resource || !Resources::Mirrors::IsSwapping())
      return nullptr;
   Hooks::Scope::Guard scope;
   return Resources::Mirrors::FindMirror(static_cast<ID3D12Resource*>(resource));
}

void* TryFindMirrorFromUnknown(void* unknown)
{
   if (!unknown || !Resources::Mirrors::IsSwapping())
      return nullptr;
   Hooks::Scope::Guard scope;
   Microsoft::WRL::ComPtr<ID3D12Resource> resource;
   if (FAILED(static_cast<IUnknown*>(unknown)->QueryInterface(IID_PPV_ARGS(&resource))))
      return nullptr;
   return Resources::Mirrors::FindMirror(resource.Get());
}
} // namespace D3D12
} // namespace Middleware
} // namespace Compat
} // namespace Luma
