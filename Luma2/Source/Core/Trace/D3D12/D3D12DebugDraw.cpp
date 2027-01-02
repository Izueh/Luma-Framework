#include "Trace/DebugDraw.hpp"
#include "Draw/Draw.hpp"
#include "Trace/DebugDrawInternal.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <memory>
#include <mutex>

#include <wrl/client.h>

#include "Game/Game.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace {

using Internal::DIM_BIT_2D;
using Internal::DIM_BIT_3D;
using Internal::DIM_BIT_ARRAY;
using Internal::DIM_BIT_MS;
using Internal::Slot;

struct D3D12Snapshot
{
   ID3D12Device* device = nullptr;
   ComPtr<ID3D12Resource> texture;
   Hooks::Lifetime::D3D12::RetainedObject lifetime;
   Slot slot = Slot::Texture2D;
   uint32_t dim_bits = DIM_BIT_2D;
   D3D12_RESOURCE_DESC desc = {};
   DXGI_FORMAT srv_format = DXGI_FORMAT_UNKNOWN;
};

// Attached to each ID3D12GraphicsCommandList via Hooks::Lifetime; reset on Reset() and resolved in submission order on ExecuteCommandLists()
struct ListDebugDrawState
{
   std::mutex mutex;
   uint64_t generation = 0;
   int32_t match_count = 0;
   int32_t captured_local_index = -1;
   bool has_address_snapshot = false;
   std::shared_ptr<D3D12Snapshot> candidate;
   std::shared_ptr<D3D12Snapshot> address_snapshot;
};

std::shared_ptr<D3D12Snapshot> active_snapshot;

bool MatchesD3D12Target(ID3D12Resource* resource, uintptr_t address)
{
   if (!resource || !address)
      return false;
   if (reinterpret_cast<uintptr_t>(resource) == address)
      return true;
   if (ID3D12Resource* original = Resources::Mirrors::FindOriginal(resource))
      return reinterpret_cast<uintptr_t>(original) == address;
   if (ID3D12Resource* mirror = Resources::Mirrors::FindMirror(resource))
      return reinterpret_cast<uintptr_t>(mirror) == address;
   return false;
}

void UpdateSnapshotInfoLocked(const std::shared_ptr<D3D12Snapshot>& snapshot)
{
   if (!snapshot || !snapshot->texture)
   {
      Internal::snapshot_info.valid = false;
      return;
   }
   Internal::snapshot_info.valid = true;
   Internal::snapshot_info.format = snapshot->srv_format;
   Internal::snapshot_info.size = {uint32_t(snapshot->desc.Width), snapshot->desc.Height, snapshot->desc.DepthOrArraySize, snapshot->desc.MipLevels};
}

bool IsCompatibleSrvFormat(DXGI_FORMAT resource_format, DXGI_FORMAT srv_format)
{
   if (srv_format == DXGI_FORMAT_UNKNOWN)
      return false;
   if (resource_format == srv_format)
      return true;
   const DXGI_FORMAT res_typeless = Utils::Format::DXGI::GetTypeless(resource_format);
   if (res_typeless == DXGI_FORMAT_UNKNOWN)
      return false;
   if (Utils::Format::DXGI::GetTypeless(srv_format) == res_typeless)
      return true;
   // Partially-typeless depth/stencil SRV formats (e.g. R24_UNORM_X8_TYPELESS / X24_TYPELESS_G8_UINT on R24G8_TYPELESS / D24_UNORM_S8_UINT)
   if (Utils::Format::DXGI::IsDepthStencil(resource_format))
      return srv_format == Utils::Format::DXGI::GetDepthReadFormat(resource_format, false) ||
         srv_format == Utils::Format::DXGI::GetDepthReadFormat(resource_format, true);
   return false;
}

constexpr D3D12_RESOURCE_STATES GRAPHICS_ONLY_STATES = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
   D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
   D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;

// Snapshots `resource` into `snapshot` on `list`.
// Resting state is D3D12_RESOURCE_STATE_COMMON so both Direct and Compute command lists can legally transition COMMON <-> COPY_DEST
// without touching PIXEL_SHADER_RESOURCE (which is illegal on async Compute lists). BindD3D12 on the Direct queue implicitly promotes COMMON -> PSR.
bool RecordSnapshot(std::shared_ptr<D3D12Snapshot>& holder, ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES current_state,
   DXGI_FORMAT view_format, bool stencil)
{
   if (!command_list || !resource)
      return false;
   const D3D12_COMMAND_LIST_TYPE list_type = command_list->GetType();
   if (list_type == D3D12_COMMAND_LIST_TYPE_BUNDLE)
      return false;
   if (list_type == D3D12_COMMAND_LIST_TYPE_COMPUTE && (current_state & GRAPHICS_ONLY_STATES) != 0)
      return false;
   const D3D12_RESOURCE_DESC desc = resource->GetDesc();
   if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || desc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN)
      return false;

   DXGI_FORMAT fallback_forced = DXGI_FORMAT_UNKNOWN;
   const DXGI_FORMAT fallback_srv_format = Internal::GetReadableSrvFormat(desc.Format, stencil, &fallback_forced);
   DXGI_FORMAT preferred_forced = DXGI_FORMAT_UNKNOWN;
   DXGI_FORMAT preferred = view_format != DXGI_FORMAT_UNKNOWN ? Internal::GetReadableSrvFormat(view_format, stencil, &preferred_forced) : fallback_srv_format;
   // Guard against upgraded mirrors whose resource format (e.g. R16G16B16A16_FLOAT) differs from the game's original view format (e.g. R11G11B10_FLOAT)
   if (!IsCompatibleSrvFormat(desc.Format, preferred))
   {
      preferred = fallback_srv_format;
      preferred_forced = fallback_forced;
   }
   const DXGI_FORMAT srv_format = preferred != DXGI_FORMAT_UNKNOWN ? preferred : fallback_srv_format;
   const DXGI_FORMAT forced_resource_format = preferred_forced != DXGI_FORMAT_UNKNOWN ? preferred_forced : fallback_forced;
   if (srv_format == DXGI_FORMAT_UNKNOWN)
      return false;

   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))) || !device)
      return false;

   Hooks::Scope::Guard scope;
   if (!holder)
      holder = std::make_shared<D3D12Snapshot>();
   const bool needs_new = !holder->texture || holder->device != device.Get() || holder->desc.Dimension != desc.Dimension ||
      holder->desc.Width != desc.Width || holder->desc.Height != desc.Height || holder->desc.DepthOrArraySize != desc.DepthOrArraySize ||
      holder->desc.MipLevels != desc.MipLevels || holder->desc.SampleDesc.Count != desc.SampleDesc.Count || holder->desc.Format != desc.Format ||
      holder->srv_format != srv_format;
   // The presenting thread may show this snapshot (BindD3D12): one it shares is replaced, not changed
   if (needs_new && holder.use_count() > 1)
      holder = std::make_shared<D3D12Snapshot>();
   D3D12Snapshot& snapshot = *holder;
   if (needs_new)
   {
      D3D12_RESOURCE_DESC copy_desc = desc;
      copy_desc.Alignment = 0;
      copy_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
      copy_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
      if (forced_resource_format != DXGI_FORMAT_UNKNOWN)
         copy_desc.Format = forced_resource_format;
      else if (const DXGI_FORMAT typeless = Utils::Format::DXGI::GetTypeless(desc.Format); typeless != DXGI_FORMAT_UNKNOWN)
         copy_desc.Format = typeless;
      const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      ComPtr<ID3D12Resource> copy;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &copy_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&copy))))
         return false;
      copy->SetName(L"Luma debug draw snapshot");
      snapshot.device = device.Get();
      snapshot.texture = copy;
      Hooks::Lifetime::D3D12::Replace(snapshot.lifetime, copy);
      snapshot.desc = desc;
      snapshot.srv_format = srv_format;
      if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      {
         snapshot.slot = Slot::Texture3D;
         snapshot.dim_bits = DIM_BIT_3D;
      }
      else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
      {
         snapshot.slot = desc.DepthOrArraySize > 1 ? Slot::Texture1DArray : Slot::Texture1D;
         snapshot.dim_bits = desc.DepthOrArraySize > 1 ? DIM_BIT_ARRAY : 0;
      }
      else
      {
         const bool ms = desc.SampleDesc.Count > 1;
         const bool arr = desc.DepthOrArraySize > 1;
         snapshot.slot = ms ? (arr ? Slot::Texture2DMSArray : Slot::Texture2DMS) : (arr ? Slot::Texture2DArray : Slot::Texture2D);
         snapshot.dim_bits = DIM_BIT_2D | (ms ? DIM_BIT_MS : 0u) | (arr ? DIM_BIT_ARRAY : 0u);
      }
   }

   Hooks::Lifetime::D3D12::Reference(command_list, snapshot.lifetime);
   std::array<D3D12_RESOURCE_BARRIER, 2> before = {};
   UINT before_count = 0;
   before[before_count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
      .Transition = {snapshot.texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST}};
   if (current_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
      before[before_count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, current_state, D3D12_RESOURCE_STATE_COPY_SOURCE}};
   command_list->ResourceBarrier(before_count, before.data());
   command_list->CopyResource(snapshot.texture.Get(), resource);
   for (UINT i = 0; i < before_count; i++)
      std::swap(before[i].Transition.StateBefore, before[i].Transition.StateAfter);
   command_list->ResourceBarrier(before_count, before.data());
   return true;
}

void RecordAddressSnapshot(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES current_state,
   DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN)
{
   ListDebugDrawState* state = Hooks::Lifetime::GetOrCreateStateCached<ListDebugDrawState>(command_list);
   if (!state)
      return;
   const uint64_t generation = Internal::target_generation.load(std::memory_order_acquire);
   std::scoped_lock lock(state->mutex);
   if (state->generation != generation)
   {
      state->generation = generation;
      state->match_count = 0;
      state->captured_local_index = -1;
      state->has_address_snapshot = false;
      state->candidate.reset();
      state->address_snapshot.reset();
   }
   state->has_address_snapshot = RecordSnapshot(state->address_snapshot, command_list, resource, current_state, view_format, false);
}

void RecordPassCandidate(ID3D12GraphicsCommandList* command_list, const PassTarget& target, ID3D12Resource* resource, D3D12_RESOURCE_STATES current_state,
   DXGI_FORMAT view_format, bool stencil)
{
   ListDebugDrawState* state = Hooks::Lifetime::GetOrCreateStateCached<ListDebugDrawState>(command_list);
   if (!state)
      return;
   const uint64_t generation = Internal::target_generation.load(std::memory_order_acquire);
   std::scoped_lock lock(state->mutex);
   if (state->generation != generation)
   {
      state->generation = generation;
      state->match_count = 0;
      state->captured_local_index = -1;
      state->has_address_snapshot = false;
      state->candidate.reset();
      state->address_snapshot.reset();
   }
   const int32_t local_index = state->match_count++;
   const int32_t wanted_offset = Internal::expected_local_offset.load(std::memory_order_relaxed);
   // At most 1 snapshot texture per matching command list: overwrite on every match for "last" (-1), or capture at the learned local offset
   if (target.instance < 0 || local_index == wanted_offset)
   {
      if (RecordSnapshot(state->candidate, command_list, resource, current_state, view_format, stencil))
         state->captured_local_index = local_index;
   }
}

void TryCaptureAddressOnCallD3D12(const Game::D3D12::Call& call, Shaders::StageSet stages, bool& handled, uintptr_t address)
{
   const bool is_compute = call.dispatch != nullptr;
   // Check output views first (RTVs, DSV, UAVs): run the draw before copying so we snapshot what this call wrote
   if (!is_compute)
   {
      for (UINT slot = 0; slot < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         const auto view = Capture::D3D12::FindBoundView(call.command_list, Readback::ViewKind::RenderTarget, ShaderStage::Pixel, slot);
         if (view && MatchesD3D12Target(view->resource, address))
         {
            if (!handled)
            {
               Draw::RunOriginal(call);
               handled = true;
            }
            ID3D12Resource* res = view->resource;
            if (ID3D12Resource* mirror = Resources::Mirrors::FindMirror(res))
               res = mirror;
            RecordAddressSnapshot(call.command_list, res, view->state.value_or(D3D12_RESOURCE_STATE_RENDER_TARGET), view->format);
            return;
         }
      }
      if (const auto dsv = Capture::D3D12::FindBoundView(call.command_list, Readback::ViewKind::Depth, ShaderStage::Pixel, 0);
         dsv && MatchesD3D12Target(dsv->resource, address))
      {
         if (!handled)
         {
            Draw::RunOriginal(call);
            handled = true;
         }
         ID3D12Resource* res = dsv->resource;
         if (ID3D12Resource* mirror = Resources::Mirrors::FindMirror(res))
            res = mirror;
         RecordAddressSnapshot(call.command_list, res, dsv->state.value_or(D3D12_RESOURCE_STATE_DEPTH_WRITE), dsv->format);
         return;
      }
   }
   const ShaderStage primary_stage = is_compute ? ShaderStage::Compute : ShaderStage::Pixel;
   for (UINT slot = 0; slot < 8; slot++)
   {
      const auto uav = Capture::D3D12::FindBoundView(call.command_list, Readback::ViewKind::UnorderedAccess, primary_stage, slot);
      if (uav && MatchesD3D12Target(uav->resource, address))
      {
         if (!handled)
         {
            Draw::RunOriginal(call);
            handled = true;
         }
         ID3D12Resource* res = uav->resource;
         if (ID3D12Resource* mirror = Resources::Mirrors::FindMirror(res))
            res = mirror;
         RecordAddressSnapshot(call.command_list, res, uav->state.value_or(D3D12_RESOURCE_STATE_UNORDERED_ACCESS), uav->format);
         return;
      }
   }
   for (const ShaderStage stage : {ShaderStage::Pixel, ShaderStage::Compute, ShaderStage::Vertex})
   {
      if (!stages.Has(stage))
         continue;
      const D3D12_RESOURCE_STATES default_srv_state =
         stage == ShaderStage::Pixel ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      for (UINT slot = 0; slot < 16; slot++)
      {
         const auto srv = Capture::D3D12::FindBoundView(call.command_list, Readback::ViewKind::ShaderResource, stage, slot);
         if (srv && MatchesD3D12Target(srv->resource, address))
         {
            ID3D12Resource* res = srv->resource;
            if (ID3D12Resource* mirror = Resources::Mirrors::FindMirror(res))
               res = mirror;
            RecordAddressSnapshot(call.command_list, res, srv->state.value_or(default_srv_state), srv->format);
            return;
         }
      }
   }
}
} // namespace

namespace Internal {

void ClearD3D12StateLocked()
{
   active_snapshot.reset();
}
} // namespace Internal

// ---- D3D12 capture, command-list tracking, and bind ----

void CaptureD3D12(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES current_state)
{
   const uintptr_t address = Internal::target_address.load(std::memory_order_acquire);
   if (!command_list || !MatchesD3D12Target(resource, address))
      return;
   if (ID3D12Resource* mirror = Resources::Mirrors::FindMirror(resource))
      resource = mirror;
   RecordAddressSnapshot(command_list, resource, current_state);
}

bool CaptureCallD3D12(const Game::D3D12::Call& call, Shaders::StageSet stages, bool handled)
{
   if (!IsActive() || !call.command_list)
      return handled;
   if (!Internal::pass_active.load(std::memory_order_acquire))
   {
      const uintptr_t address = Internal::target_address.load(std::memory_order_acquire);
      if (address)
         TryCaptureAddressOnCallD3D12(call, stages, handled, address);
      return handled;
   }

   std::optional<PassTarget> target;
   Options options;
   {
      std::scoped_lock lock(Internal::mutex);
      target = Internal::pass_target;
      options = Internal::current_options;
   }
   if (!target || !target->luma_pass.empty() || !stages.Has(target->stage))
      return handled;

   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(call.command_list);
   const Shaders::Database::Shader* shader = bound.tracked ? bound.tracked->shaders[size_t(target->stage)] : nullptr;
   const uint64_t pipeline_hash = bound.tracked ? bound.tracked->pipeline_hash : 0;
   const uint32_t shader_hash = shader ? shader->hash : 0;
   const uintptr_t native_object = reinterpret_cast<uintptr_t>(bound.game);
   if (!Internal::MatchesPassIdentity(*target, options, pipeline_hash, shader_hash, native_object, GetCurrentThreadId()))
      return handled;

   Readback::ViewKind kind = Readback::ViewKind::RenderTarget;
   D3D12_RESOURCE_STATES default_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
   bool stencil = false;
   switch (target->mode)
   {
   case ViewMode::RenderTarget:
      kind = Readback::ViewKind::RenderTarget;
      default_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
      break;
   case ViewMode::Depth:
      kind = Readback::ViewKind::Depth;
      default_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
      break;
   case ViewMode::Stencil:
      kind = Readback::ViewKind::Stencil;
      default_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
      stencil = true;
      break;
   case ViewMode::ShaderResource:
      kind = Readback::ViewKind::ShaderResource;
      default_state = target->stage == ShaderStage::Pixel ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      break;
   case ViewMode::UnorderedAccess:
      kind = Readback::ViewKind::UnorderedAccess;
      default_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      break;
   default: return handled;
   }

   // For output views (RTV/UAV/DSV), run the draw first so we snapshot what this call wrote
   if (!handled && target->mode != ViewMode::ShaderResource)
   {
      Draw::RunOriginal(call);
      handled = true;
   }

   const std::optional<Capture::D3D12::BoundView> view = Capture::D3D12::FindBoundView(call.command_list, kind, target->stage, target->slot);
   if (!view || !view->resource)
      return handled;
   ID3D12Resource* resource = view->resource;
   DXGI_FORMAT view_format = view->format;
   if (ID3D12Resource* mirror = Resources::Mirrors::FindMirror(resource))
   {
      resource = mirror;
      view_format = DXGI_FORMAT_UNKNOWN;
   }
   RecordPassCandidate(call.command_list, *target, resource, view->state.value_or(default_state), view_format, stencil);
   return handled;
}

void ResetCommandListD3D12(ID3D12GraphicsCommandList* command_list)
{
   if (!command_list)
      return;
   if (ListDebugDrawState* state = Hooks::Lifetime::GetState<ListDebugDrawState>(command_list))
   {
      std::scoped_lock lock(state->mutex);
      // Keep the allocated snapshot texture cached for reuse across frames; only reset per-recording counters.
      // If DebugDraw is no longer active (or generation changed), release the cached texture so VRAM is reclaimed.
      const uint64_t generation = Internal::target_generation.load(std::memory_order_acquire);
      if (!IsActive() || state->generation != generation)
      {
         state->candidate.reset();
         state->address_snapshot.reset();
      }
      state->match_count = 0;
      state->captured_local_index = -1;
      state->has_address_snapshot = false;
   }
}

void ExecuteCommandListsD3D12(ID3D12CommandQueue*, UINT count, ID3D12CommandList* const* command_lists)
{
   if (!IsActive() || !command_lists || count == 0)
      return;
   const uint64_t generation = Internal::target_generation.load(std::memory_order_acquire);
   for (UINT i = 0; i < count; i++)
   {
      ComPtr<ID3D12GraphicsCommandList> command_list;
      if (!command_lists[i] || FAILED(command_lists[i]->QueryInterface(IID_PPV_ARGS(&command_list))))
         continue;
      ListDebugDrawState* state = Hooks::Lifetime::GetState<ListDebugDrawState>(command_list.Get());
      if (!state)
         continue;

      int32_t match_count = 0;
      int32_t captured_local_index = -1;
      std::shared_ptr<D3D12Snapshot> candidate;
      std::shared_ptr<D3D12Snapshot> addr_snap;
      {
         std::scoped_lock lock(state->mutex);
         if (state->generation != generation)
            continue;
         match_count = state->match_count;
         captured_local_index = state->captured_local_index;
         if (match_count > 0 && captured_local_index >= 0)
            candidate = state->candidate;
         if (state->has_address_snapshot)
            addr_snap = state->address_snapshot;
      }

      if (addr_snap && addr_snap->texture)
      {
         std::scoped_lock lock(Internal::mutex);
         active_snapshot = std::move(addr_snap);
         UpdateSnapshotInfoLocked(active_snapshot);
         Internal::captured_this_frame = true;
      }
      if (match_count > 0)
      {
         std::scoped_lock lock(Internal::mutex);
         if (!Internal::pass_target)
            continue;
         const int32_t target_instance = Internal::pass_target->instance;
         const int32_t start = Internal::frame_instance_counter.fetch_add(match_count, std::memory_order_relaxed);
         if (target_instance < 0)
         {
            if (candidate && candidate->texture)
            {
               active_snapshot = std::move(candidate);
               UpdateSnapshotInfoLocked(active_snapshot);
               Internal::captured_this_frame = true;
            }
         }
         else if (target_instance >= start && target_instance < start + match_count)
         {
            const int32_t needed_offset = target_instance - start;
            // Self-corrects in 1 frame if parallel list counts shift, keeping VRAM to 1 texture per matching list
            Internal::expected_local_offset.store(needed_offset, std::memory_order_relaxed);
            if (captured_local_index == needed_offset && candidate && candidate->texture)
            {
               active_snapshot = std::move(candidate);
               UpdateSnapshotInfoLocked(active_snapshot);
               Internal::captured_this_frame = true;
            }
         }
      }
   }
}

void CaptureSrPassD3D12(ID3D12GraphicsCommandList* command_list, std::string_view pass_name, ID3D12Resource* color, ID3D12Resource* depth,
   ID3D12Resource* motion_vectors, ID3D12Resource* exposure, ID3D12Resource* reactive, ID3D12Resource* transparency, ID3D12Resource* output)
{
   if (!IsActive() || !command_list)
      return;
   const std::array<ID3D12Resource*, 6> inputs = {color, depth, motion_vectors, exposure, reactive, transparency};
   if (Internal::pass_active.load(std::memory_order_acquire))
   {
      const std::optional<PassTarget> target = GetPassTarget();
      if (!target || target->luma_pass.empty() || target->luma_pass != pass_name)
         return;
      if (target->mode == ViewMode::RenderTarget && target->slot == 0 && output)
         RecordPassCandidate(command_list, *target, output, D3D12_RESOURCE_STATE_RENDER_TARGET, DXGI_FORMAT_UNKNOWN, false);
      else if (target->mode == ViewMode::ShaderResource && target->slot < inputs.size() && inputs[target->slot])
         RecordPassCandidate(command_list, *target, inputs[target->slot], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, DXGI_FORMAT_UNKNOWN, false);
      return;
   }
   const uintptr_t address = Internal::target_address.load(std::memory_order_acquire);
   if (!address)
      return;
   if (MatchesD3D12Target(output, address))
   {
      RecordAddressSnapshot(command_list, output, D3D12_RESOURCE_STATE_RENDER_TARGET);
      return;
   }
   for (ID3D12Resource* res : inputs)
   {
      if (MatchesD3D12Target(res, address))
      {
         RecordAddressSnapshot(command_list, res, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
         return;
      }
   }
}

bool BindD3D12(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE table_start, uint32_t view_increment, uint32_t& custom_data_2, float& custom_data_3)
{
   if (!IsActive() || !device)
      return false;
   std::scoped_lock lock(Internal::mutex);
   if (!active_snapshot || !active_snapshot->texture || active_snapshot->device != device || !Internal::HasFreshSnapshotLocked())
      return false;
   D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {.Format = active_snapshot->srv_format, .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
   switch (active_snapshot->slot)
   {
   case Slot::Texture2D:
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv_desc.Texture2D = {0, active_snapshot->desc.MipLevels, 0, 0.f};
      break;
   case Slot::Texture2DMS:
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
      break;
   case Slot::Texture2DArray:
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      srv_desc.Texture2DArray = {0, active_snapshot->desc.MipLevels, 0, active_snapshot->desc.DepthOrArraySize, 0, 0.f};
      break;
   case Slot::Texture2DMSArray:
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
      srv_desc.Texture2DMSArray = {0, active_snapshot->desc.DepthOrArraySize};
      break;
   case Slot::Texture3D:
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      srv_desc.Texture3D = {0, active_snapshot->desc.MipLevels, 0.f};
      break;
   case Slot::Texture1D:
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
      srv_desc.Texture1D = {0, active_snapshot->desc.MipLevels, 0.f};
      break;
   case Slot::Texture1DArray:
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
      srv_desc.Texture1DArray = {0, active_snapshot->desc.MipLevels, 0, active_snapshot->desc.DepthOrArraySize, 0.f};
      break;
   }
   const D3D12_CPU_DESCRIPTOR_HANDLE handle = {table_start.ptr + SIZE_T(active_snapshot->slot) * view_increment};
   device->CreateShaderResourceView(active_snapshot->texture.Get(), &srv_desc, handle);
   const Options effective = ResolveBindOptions(Internal::current_options, active_snapshot->srv_format);
   custom_data_2 = PackFlags(effective, active_snapshot->dim_bits);
   custom_data_3 = float(std::max(effective.mip_level, 0));
   return true;
}

void ReleaseD3D12(const ID3D12Device* device)
{
   std::scoped_lock lock(Internal::mutex);
   if (active_snapshot && active_snapshot->device == device)
   {
      active_snapshot.reset();
      Internal::snapshot_info = {};
      Internal::captured_this_frame = false;
      Internal::captured_prev_frame = false;
   }
}
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
