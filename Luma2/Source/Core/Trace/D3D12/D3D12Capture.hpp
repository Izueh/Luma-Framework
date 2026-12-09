#pragma once

#if DEVELOPMENT
#include <array>
#include <cstdint>
#include <string_view>

#include <d3d12.h>

#include "Game/GameEvents.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/CbufferTracker.hpp"
#include "Trace/ResourceReadback.hpp"

// Trace capture on D3D12. A command list records what the game sets on it (root signatures and arguments, render targets,
// viewports, topology), and its calls' events while a capture runs; the events go into the frame when a queue executes the list,
// in submission order. A call's state is read through the root layout: its tables' descriptors (Resources::Descriptors::D3D12),
// its root descriptors by GPU address, its constants; the fixed-function state from the pipeline's desc. Development builds only.
namespace Luma {
namespace Trace {
namespace Capture {
namespace D3D12 {
// Command-list state recording (from the game's calls; Luma's own aren't hooked)
void RecordReset(ID3D12GraphicsCommandList* command_list);
void RecordClearState(ID3D12GraphicsCommandList* command_list);
void RecordRootSignature(ID3D12GraphicsCommandList* command_list, bool compute, ID3D12RootSignature* root_signature);
void RecordRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil);
void RecordRootTable(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table);
void RecordRootDescriptor(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address);
void RecordRootConstants(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, UINT count, const void* values, UINT offset);
void RecordViewports(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_VIEWPORT* viewports);
void RecordScissorRects(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RECT* rects);
void RecordTopology(ID3D12GraphicsCommandList* command_list, D3D12_PRIMITIVE_TOPOLOGY topology);
void RecordBlendFactor(ID3D12GraphicsCommandList* command_list, const FLOAT factor[4]);
void RecordStencilRef(ID3D12GraphicsCommandList* command_list, UINT stencil_ref);
// The list's transitions, for the states a readback's barriers start from
void RecordBarrier(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RESOURCE_BARRIER* barriers);

// Event capture
struct Recording
{
   Event event;
   ID3D12GraphicsCommandList* command_list = nullptr;
};

// While capturing, before the game's draw events
Recording BeginDraw(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DrawCall& draw);
Recording BeginDispatch(ID3D12GraphicsCommandList* command_list, const Game::D3D12::DispatchCall& dispatch);
// Kept by the list until a queue executes it
void End(Recording recording, Outcome outcome = Outcome::Ran);
// A fullscreen shader pair drawn with the game's existing graphics root bindings and a Luma render target.
void AddFullscreenPass(ID3D12GraphicsCommandList* command_list, uint32_t vertex_entry, const Shaders::CompiledShader& vertex_shader, uint32_t pixel_entry,
   const Shaders::CompiledShader& pixel_shader, ID3D12Resource* target, DXGI_FORMAT format, const D3D12_VIEWPORT& viewport, const D3D12_RECT& scissor,
   ID3D12Resource* second_target = nullptr, DXGI_FORMAT second_format = DXGI_FORMAT_UNKNOWN);
// While capturing, as the game made the call (before Luma redirects it to mirrors): a copy or a resolve, a view or resource cleared.
// Kept by the list until a queue executes it, like its draws.
void AddCopy(ID3D12GraphicsCommandList* command_list, std::string_view name, ID3D12Resource* destination, ID3D12Resource* source, const Copy& copy);
void AddClear(ID3D12GraphicsCommandList* command_list, std::string_view name, ID3D12Resource* resource, const std::array<float, 4>& values);
void AddClear(ID3D12GraphicsCommandList* command_list, std::string_view name, D3D12_CPU_DESCRIPTOR_HANDLE view, const std::array<float, 4>& values);
void AddSrPass(ID3D12GraphicsCommandList* command_list, const SrInfo& info, ID3D12Resource* color, ID3D12Resource* depth, ID3D12Resource* motion_vectors,
   ID3D12Resource* exposure, ID3D12Resource* reactive, ID3D12Resource* transparency, ID3D12Resource* output);
// The bundle's events go into the list where it runs
void RecordExecuteBundle(ID3D12GraphicsCommandList* command_list, ID3D12GraphicsCommandList* bundle);
// The lists' events go into the frame, in this order
void RecordExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists);

// Readback view queries
struct BoundView
{
   ID3D12Resource* resource = nullptr; // Alive: the game's call reads or writes it
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // The view's, unknown for a view without a desc
   // The state the resource is in at the call, when the list knows it (a render target and a UAV are in theirs alone)
   std::optional<D3D12_RESOURCE_STATES> state;
};

// The view of the call about to run on `list` at `slot` (space 0) of `stage`, from the list's record
std::optional<BoundView> FindBoundView(ID3D12GraphicsCommandList* command_list, Readback::ViewKind view, ShaderStage stage, uint32_t slot);
// The state `list` last moved `resource` to with a barrier, if it did
std::optional<D3D12_RESOURCE_STATES> FindListState(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource);

// Cbuffer tracking and shader skipping
// The trace's action on a shader of the call's pipeline (at one of `stages`) skips the call
bool IsSkipped(ID3D12GraphicsCommandList* command_list, Shaders::StageSet stages);
// While Track is active, before the game's draw events: copies the tracked slot if this is the tracked call (from an upload heap)
std::optional<Track::Target> TrackCall(ID3D12GraphicsCommandList* command_list, Shaders::StageSet stages);
// The replacement's requests have been bound, so Luma's upload bytes are available.
void ReadLumaCbuffers(ID3D12GraphicsCommandList* command_list, Recording* recording, const std::optional<Track::Target>& target);
// Presenting thread, at a D3D12 present: the last copy of the tracked slot this frame into Track (none: the reading is stale)
void ReadBackTracked();
} // namespace D3D12
} // namespace Capture
} // namespace Trace
} // namespace Luma
#endif
