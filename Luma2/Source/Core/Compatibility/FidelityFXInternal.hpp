#pragma once

#include <cstdint>

struct ffxApiHeader;

namespace Luma {
namespace Compatibility {
namespace FidelityFX {

// The two bundled FidelityFX kits ship different versions of the same API header. Keep their descriptors in separate translation units.
using DescriptorCall = uint32_t (*)(void**, const ffxApiHeader*);
bool IsFrameGenerationCreate(const ffxApiHeader& header);
uint32_t ConfigureFrameGeneration(void** context, const ffxApiHeader* desc, DescriptorCall configure);
uint32_t DispatchFrameGeneration(void** context, const ffxApiHeader* desc, DescriptorCall dispatch);
bool UseMirror(void*& resource);
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
