#pragma once

namespace Luma {
namespace UI {
namespace Panels {
#if DEVELOPMENT
// Development "Profile" tab: hitch recorder (start, stop, mark, reports) and D3D12 deferred-release counters
void DrawProfile();
#endif
} // namespace Panels
} // namespace UI
} // namespace Luma
