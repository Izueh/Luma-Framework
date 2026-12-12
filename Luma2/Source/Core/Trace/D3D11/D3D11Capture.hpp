#pragma once

#if DEVELOPMENT
#include <array>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include <d3d11.h>
#include <wrl/client.h>

#include "Game/Game.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Trace/CbufferTracker.hpp"
#include "Trace/FrameCapture.hpp"

namespace Luma {
namespace Trace {
namespace Capture {
namespace D3D11 {

// ---- Event capture ----

struct Recording
{
   Event event;
   Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
   // Indexed by event.constant_buffers; read back at present.
   std::vector<std::pair<size_t, Microsoft::WRL::ComPtr<ID3D11Buffer>>> copies;
};

// Inside a Luma scope, while capturing. The viewports, blend and depth state of game calls come from the bound-state cache.
Recording BeginDraw(ID3D11DeviceContext* context, const Game::D3D11::DrawCall& draw);
Recording BeginDispatch(ID3D11DeviceContext* context, const Game::D3D11::DispatchCall& dispatch);
// With the Luma pass's state still bound; shader is its "name"_h.
Recording BeginPass(ID3D11DeviceContext* context, std::string_view name, ShaderStage stage, uint64_t shader);
void End(Recording recording, Outcome outcome = Outcome::Ran);

// While capturing, as the game made the call (before Luma redirects it to mirrors): a copy or a resolve, a view cleared, a resource
// written by the CPU. `name` is the native function's.
void AddCopy(ID3D11DeviceContext* context, std::string_view name, ID3D11Resource* destination, ID3D11Resource* source, const Copy& copy);
void AddClear(ID3D11DeviceContext* context, std::string_view name, ID3D11View* view, const std::array<float, 4>& values);
void AddWrite(ID3D11DeviceContext* context, std::string_view name, ID3D11Resource* resource, const CpuAccess& access = {}, EventType type = EventType::CpuWrite);
void AddSrPass(ID3D11DeviceContext* context, const SrInfo& info, ID3D11Resource* color, ID3D11Resource* depth, ID3D11Resource* motion_vectors,
   ID3D11Resource* exposure, ID3D11Resource* reactive, ID3D11Resource* transparency, ID3D11Resource* output);

// ---- Cbuffer tracking and shader skipping ----

// A skip action on any shader in stages skips the whole call.
bool IsSkipped(ID3D11DeviceContext* context, Shaders::StageSet stages);
// While Track is active, before the game's draw callbacks: copies the tracked slot if this is the tracked call (`stages` are the
// call's)
std::optional<Track::Target> TrackCall(ID3D11DeviceContext* context, Shaders::StageSet stages);
// Named Luma buffers become readable after the requests were bound, before any game buffers are restored.
void ReadLumaCbuffers(ID3D11DeviceContext* context, Recording* recording, const std::optional<Track::Target>& target);
// While Track is active: a deferred context's copy belongs to the command list it ended in, and is read once that list was executed
void FinishCommandList(const ID3D11DeviceContext* context, const ID3D11CommandList* command_list);
void MergeCommandList(ID3D11DeviceContext* context, const ID3D11CommandList* command_list);

// ---- Present readbacks ----

// Presenting thread: the newest copy of the tracked slot whose contents are there read back into Track (none: the reading is stale)
void ReadBackTracked();
// Presenting thread, before Capture::FinishFrame: the copies read back into their events
void ReadBackConstantBuffers();
} // namespace D3D11
} // namespace Capture
} // namespace Trace
} // namespace Luma
#endif
