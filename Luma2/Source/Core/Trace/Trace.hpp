#pragma once

#include <cstdint>
#include <string_view>

struct ID3D11DeviceContext;
struct ID3D12GraphicsCommandList;

namespace Luma {
namespace Trace {
namespace Capture {
#if DEVELOPMENT
// Right after the fullscreen draw, with its state still bound; no-op outside a Development capture.
// `pixel_shader` is the pass's Luma shader ("name"_h): its reflection names the bindings read back
void RecordLumaPass(ID3D11DeviceContext* context, std::string_view name, uint64_t pixel_shader);
void RecordLumaPass(ID3D12GraphicsCommandList* command_list, std::string_view name);
#else
inline void RecordLumaPass(ID3D11DeviceContext*, std::string_view, uint64_t) {}

inline void RecordLumaPass(ID3D12GraphicsCommandList*, std::string_view) {}
#endif
} // namespace Capture
} // namespace Trace
} // namespace Luma
