#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "Compatibility/Compatibility.hpp"

namespace Luma {
namespace Compatibility {
namespace Ngx {
void OnModuleLoaded(std::wstring_view name, void* base);
}

namespace Streamline {
void OnModuleLoaded(std::wstring_view name, void* base);
}

namespace FidelityFX {
void OnModuleLoaded(std::wstring_view name, void* base);
}

namespace XeSS {
void OnModuleLoaded(std::wstring_view name, void* base);
}

// What the hooks apply: Options with the Development and Test settings over them, nothing while Luma is off
bool ShouldMirrorResources();
std::optional<bool> GetForceHdr();
std::optional<bool> GetForceAutoExposure();
std::optional<float> GetForcePreExposure();
std::optional<uint32_t> GetForceRenderPreset();

void RecordNativeFgActive(std::string_view provider);

// ---- Status counters ----

void MarkNgxHooked();
void MarkStreamlineHooked();
void MarkFfxHooked();
void MarkXeSSHooked();
void MarkXeSSFgHooked();
void RecordSrCall();
void RecordFgCall();
void RecordMirroredResource(uint64_t count = 1);
void RecordHdrOverride();

// Luma's mirror standing in for a resource the game passes (null without one, or while mirrors aren't swapped in)
namespace D3D11 {
void* FindMirrorResource(void* resource);
// For a library's API-agnostic resource (Streamline's sl::Resource::native): null if it isn't a D3D11 resource
void* TryFindMirrorFromUnknown(void* unknown);
} // namespace D3D11

namespace D3D12 {
void* FindMirrorResource(void* resource);
void* TryFindMirrorFromUnknown(void* unknown);
} // namespace D3D12
} // namespace Compatibility
} // namespace Luma
