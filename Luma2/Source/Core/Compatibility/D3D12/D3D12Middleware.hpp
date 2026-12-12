#pragma once

namespace Luma {
namespace Compat {
namespace Middleware {
namespace D3D12 {
// Returns the active mirror for a D3D12 resource (or nullptr if none / not a D3D12 resource).
void* FindMirrorResource(void* resource);
// Safe IUnknown check + mirror lookup for API-agnostic callers (e.g. Streamline sl::Resource::native).
void* TryFindMirrorFromUnknown(void* unknown);
} // namespace D3D12
} // namespace Middleware
} // namespace Compat
} // namespace Luma
