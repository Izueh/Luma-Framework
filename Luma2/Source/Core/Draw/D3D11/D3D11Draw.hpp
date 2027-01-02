#pragma once

#include "Draw/Draw.hpp"

namespace Luma {
namespace Draw {
namespace D3D11 {

// What the game bound last on a context, in the groups recorded (Draw::GetRecorded). Calls made inside a Luma scope (Luma's own,
// a draw callback's) aren't seen: a pass restoring what it changed keeps it true.
struct RecordedContextBindings
{
   std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports = {};
   UINT viewport_count = 0;
   std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissor_rects = {};
   UINT scissor_count = 0;
   // Valid while bound: the context holds them
   ID3D11BlendState* blend = nullptr;
   std::array<FLOAT, 4> blend_factor = {1.f, 1.f, 1.f, 1.f};
   UINT sample_mask = UINT_MAX;
   ID3D11DepthStencilState* depth = nullptr;
   UINT stencil_ref = 0;
};

// Null for a context without private data
const RecordedContextBindings* GetBound(ID3D11DeviceContext* context);

void RecordViewports(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports);
void RecordScissorRects(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects);
void RecordBlendState(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT blend_factor[4], UINT sample_mask);
void RecordDepthStencilState(ID3D11DeviceContext* context, ID3D11DepthStencilState* state, UINT stencil_ref);
// ClearState, or a command list finished or executed without restoring the state
void ForgetBoundState(ID3D11DeviceContext* context);

} // namespace D3D11
} // namespace Draw
} // namespace Luma
