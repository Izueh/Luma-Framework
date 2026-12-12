#pragma once

namespace Luma {
namespace Compat {
namespace Middleware {
namespace D3D11 {
// Returns the active mirror for a D3D11 resource (or nullptr if none / not a D3D11 resource).
void* FindMirrorResource(void* resource);
// Safe IUnknown check + mirror lookup for API-agnostic callers (e.g. Streamline sl::Resource::native).
void* TryFindMirrorFromUnknown(void* unknown);
} // namespace D3D11
} // namespace Middleware
} // namespace Compat
} // namespace Luma
