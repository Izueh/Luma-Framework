#include "Game/D3D12/D3D12DrawEvents.hpp"

#include <array>
#include <mutex>
#include <unordered_map>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGeneration.hpp"
#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Trace/D3D12/D3D12Capture.hpp"
#if DEVELOPMENT
#include "Trace/D3D12/D3D12Readback.hpp"
#include "Trace/ResourceReadback.hpp"
#endif

// Inside Luma::Game, `Shaders` and `Frame` are the game API's namespaces: Core's are named with Luma::
namespace Luma {
namespace Game {
namespace DrawEvents {
namespace D3D12 {
namespace {
using List = ID3D12GraphicsCommandList;
using Luma::Shaders::Variants::D3D12::BoundPipeline;

Luma::Shaders::StageSet GetVariantStages(List* command_list, Luma::Shaders::StageSet stages)
{
   const BoundPipeline bound = Luma::Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   return bound.built ? bound.built->variant_stages & stages : Luma::Shaders::StageSet();
}

struct ListDevice
{
   ID3D12Device* device = nullptr;
   DeviceData* device_data = nullptr;
};

ListDevice GetListDevice(List* command_list)
{
   ListDevice* cached = Hooks::Lifetime::GetOrCreateStateCached<ListDevice>(command_list);
   if (cached && cached->device)
      return *cached;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return {};
   const ListDevice resolved = {device.Get(), device ? Devices::Find(device.Get()) : nullptr};
   if (cached && resolved.device)
      *cached = resolved;
   return resolved;
}

DrawResult RunEvents(List* command_list, const Game::D3D12::DrawCall* draw, const Game::D3D12::DispatchCall* dispatch, Luma::Shaders::StageSet stages)
{
   if (!Settings::IsEnabled())
      return DrawResult::None;
   const BoundPipeline bound = Luma::Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   const ListDevice list_dev = GetListDevice(command_list);
   Game::D3D12::Call call = {
      .device = list_dev.device,
      .command_list = command_list,
      .device_data = list_dev.device_data,
      .draw = draw,
      .dispatch = dispatch,
      .pipeline = bound.game,
      .variant_stages = bound.built ? bound.built->variant_stages & stages : Luma::Shaders::StageSet(),
   };
   for (size_t stage = 0; bound.tracked && stage < call.hashes.size(); stage++)
   {
      if (stages.Has(ShaderStage(stage)) && bound.tracked->shaders[stage])
         call.hashes[stage] = bound.tracked->shaders[stage]->hash;
   }
   return Registry::DispatchDrawEvents<Api::D3D12>(call, stages, [&] { return GetVariantStages(command_list, stages); });
}
} // namespace

DrawResult Run(List* command_list, const Game::D3D12::DrawCall& draw)
{
   return RunEvents(command_list, &draw, nullptr, Luma::Shaders::GRAPHICS_STAGES);
}

DrawResult Run(List* command_list, const Game::D3D12::DispatchCall& dispatch)
{
   return RunEvents(command_list, nullptr, &dispatch, Luma::Shaders::COMPUTE_STAGES);
}
} // namespace D3D12
} // namespace DrawEvents

void Game::UseOriginal(const Game::D3D12::Call& call)
{
   Luma::Shaders::Variants::D3D12::UseOriginal(call.command_list);
}

std::optional<D3D12_VIEWPORT> Game::GetViewport(ID3D12GraphicsCommandList* command_list, UINT index)
{
   const std::optional<Luma::Resources::Mirrors::D3D12::ListScalingSnapshot> snapshot = Luma::Resources::Mirrors::D3D12::GetListScalingSnapshot(command_list);
   if (!snapshot || index >= snapshot->game_viewport_count)
      return std::nullopt;
   return snapshot->game_viewports[index];
}

ID3D12Resource* Game::TagBoundSRV(const Game::D3D12::Call& call, ShaderStage stage, UINT slot, uint64_t name_hash)
{
   return Luma::Resources::Database::TagBoundSRV(call.command_list, stage, slot, name_hash);
}

ID3D12Resource* Game::TagBoundRTV(const Game::D3D12::Call& call, UINT slot, uint64_t name_hash)
{
   return Luma::Resources::Database::TagBoundRTV(call.command_list, slot, name_hash);
}

ID3D12Resource* Game::TagBoundDSV(const Game::D3D12::Call& call, uint64_t name_hash)
{
   return Luma::Resources::Database::TagBoundDSV(call.command_list, name_hash);
}

ID3D12Resource* Game::EnsureTexture(ID3D12Device* device, uint64_t name_hash, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
{
   return Luma::Resources::Database::EnsureTexture(device, name_hash, width, height, format, flags);
}

ID3D12Resource* Game::GetResource(ID3D12Device* device, uint64_t name_hash)
{
   return Luma::Resources::Database::GetResource(device, name_hash);
}

D3D12_CPU_DESCRIPTOR_HANDLE Game::GetRTV(ID3D12Device* device, uint64_t name_hash)
{
   return Luma::Resources::Database::GetRTV(device, name_hash);
}

bool Game::ReadBoundCBuffer(const Game::D3D12::Call& call, ShaderStage stage, UINT slot, std::span<std::byte> destination)
{
   return Luma::Resources::Database::D3D12::ReadBoundCBuffer(call.command_list, stage, slot, destination);
}

ID3D12Resource* Game::FindMirror(ID3D12Resource* resource)
{
   return Luma::Resources::Mirrors::FindMirror(resource);
}

ID3D12Resource* Game::FindOriginal(ID3D12Resource* mirror)
{
   return Luma::Resources::Mirrors::FindOriginal(mirror);
}

D3D12_CPU_DESCRIPTOR_HANDLE Game::FindMirrorHandle(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
   return Luma::Resources::Mirrors::D3D12::FindMirrorHandle(handle);
}

D3D12_CPU_DESCRIPTOR_HANDLE Game::FindOriginalHandle(D3D12_CPU_DESCRIPTOR_HANDLE mirror_handle)
{
   return Luma::Resources::Mirrors::D3D12::FindOriginalHandle(mirror_handle);
}

ID3D12Resource* Game::GetDescriptorResource(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
   return Luma::Resources::Mirrors::D3D12::GetDescriptorResource(handle);
}

std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> Game::GetResourceDescriptors(ID3D12Resource* resource)
{
   return Luma::Resources::Mirrors::D3D12::GetResourceDescriptors(resource);
}

namespace {
struct FullscreenPsoKey
{
   ID3D12RootSignature* root_sig = nullptr;
   uint64_t vs_hash = 0;
   uint64_t ps_hash = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   DXGI_FORMAT second_format = DXGI_FORMAT_UNKNOWN;
   uint64_t generation = 0;

   bool operator==(const FullscreenPsoKey&) const = default;
};

struct FullscreenPsoKeyHash
{
   size_t operator()(const FullscreenPsoKey& k) const noexcept
   {
      size_t h = reinterpret_cast<uintptr_t>(k.root_sig);
      h ^= k.vs_hash + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
      h ^= k.ps_hash + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
      h ^= size_t(k.format) * 0x517cc1b727220a95ULL;
      h ^= size_t(k.second_format) * 0x94d049bb133111ebULL;
      h ^= k.generation;
      return h;
   }
};

struct FullscreenCachedPso
{
   Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
   std::vector<uint32_t> entries;
   uint32_t table = Luma::Resources::Database::D3D12::NO_TABLE;
};

struct FullscreenPsoCache
{
   std::mutex mutex;
   std::unordered_map<FullscreenPsoKey, FullscreenCachedPso, FullscreenPsoKeyHash> psos;
};
} // namespace

bool Game::DrawFullscreenToEntry(const Game::D3D12::Call& call, uint64_t vertex_shader_hash, uint64_t pixel_shader_hash, uint64_t target_entry_hash,
   DXGI_FORMAT target_format, Math::uint2 viewport_size, const Luma::Resources::Database::CustomData& custom, FullscreenTarget second_target)
{
   if (!call.command_list || viewport_size.x == 0 || viewport_size.y == 0)
      return false;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(call.command_list->GetDevice(IID_PPV_ARGS(&device))) || !device)
      return false;

   const Luma::Shaders::Variants::D3D12::BoundPipeline bound = Luma::Shaders::Variants::D3D12::GetBoundPipeline(call.command_list);
   ID3D12RootSignature* root_sig = bound.tracked ? bound.tracked->root_signature.Get() : nullptr;
   if (!root_sig)
      return false;

   const std::optional<uint32_t> vs_entry = Luma::Resources::Database::Find(vertex_shader_hash);
   const std::optional<uint32_t> ps_entry = Luma::Resources::Database::Find(pixel_shader_hash);
   if (!vs_entry || !ps_entry)
      return false;
   const std::shared_ptr<Luma::Shaders::Store> store = Luma::Shaders::GetStore(device.Get());
   if (!store)
      return false;
   const Luma::Resources::Database::ShaderState vs_state = Luma::Resources::Database::GetShader(*store, *vs_entry);
   const Luma::Resources::Database::ShaderState ps_state = Luma::Resources::Database::GetShader(*store, *ps_entry);
   if (!vs_state.compiled || !ps_state.compiled || vs_state.compiled->bytecode.empty() || ps_state.compiled->bytecode.empty())
      return false;

   const std::array targets = {FullscreenTarget{target_entry_hash, target_format}, second_target};
   const UINT target_count = second_target.entry ? 2u : 1u;
   std::array<ID3D12Resource*, 2> resources = {};
   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> rtvs = {};
   for (UINT slot = 0; slot < target_count; ++slot)
   {
      resources[slot] = Luma::Resources::Database::D3D12::ReferenceResource(call.command_list, targets[slot].entry);
      rtvs[slot] = Luma::Resources::Database::GetRTV(device.Get(), targets[slot].entry);
      if (!resources[slot] || !rtvs[slot].ptr || targets[slot].format == DXGI_FORMAT_UNKNOWN)
         return false;
   }
   if (resources[0] == resources[1])
      return false;

   FullscreenPsoCache* cache = Hooks::Lifetime::GetOrCreateStateCached<FullscreenPsoCache>(device.Get());
   if (!cache)
      return false;

   const FullscreenPsoKey key = {root_sig, vertex_shader_hash, pixel_shader_hash, target_format,
      target_count == 2 ? second_target.format : DXGI_FORMAT_UNKNOWN, Luma::Resources::Database::GetGeneration(*store)};
   FullscreenCachedPso cached;
   bool found_cached = false;
   {
      std::scoped_lock lock(cache->mutex);
      if (const auto it = cache->psos.find(key); it != cache->psos.end())
      {
         cached = it->second;
         found_cached = cached.pso != nullptr;
      }
   }
   if (!found_cached)
   {
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = root_sig;
      desc.VS = {vs_state.compiled->bytecode.data(), vs_state.compiled->bytecode.size()};
      desc.PS = {ps_state.compiled->bytecode.data(), ps_state.compiled->bytecode.size()};
      desc.BlendState.RenderTarget[0] = {
         .BlendEnable = FALSE,
         .LogicOpEnable = FALSE,
         .SrcBlend = D3D12_BLEND_ONE,
         .DestBlend = D3D12_BLEND_ZERO,
         .BlendOp = D3D12_BLEND_OP_ADD,
         .SrcBlendAlpha = D3D12_BLEND_ONE,
         .DestBlendAlpha = D3D12_BLEND_ZERO,
         .BlendOpAlpha = D3D12_BLEND_OP_ADD,
         .LogicOp = D3D12_LOGIC_OP_NOOP,
         .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL,
      };
      desc.SampleMask = UINT_MAX;
      desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
      desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      desc.NumRenderTargets = target_count;
      for (UINT slot = 0; slot < target_count; ++slot)
         desc.RTVFormats[slot] = targets[slot].format;
      desc.SampleDesc.Count = 1;
      Hooks::Scope::Guard scope;
      if (const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&cached.pso)); FAILED(hr))
      {
         static bool logged = false;
         if (!std::exchange(logged, true))
            Log::Warning("DrawFullscreenToEntry: CreateGraphicsPipelineState failed (0x{:08X}) for ps 0x{:016X} format {}", uint32_t(hr), pixel_shader_hash, uint32_t(target_format));
         return false;
      }
      Luma::Resources::Database::D3D12::TextureEntriesBySlot texture_entries;
      texture_entries.fill(UINT32_MAX);
      bool has_textures = false;
      const auto add_requests = [&](const std::vector<Luma::Shaders::Request>& requests) {
         for (const Luma::Shaders::Request& req : requests)
         {
            if (!std::ranges::contains(cached.entries, req.entry))
               cached.entries.push_back(req.entry);
            if (!Luma::Resources::Database::IsTexture(Luma::Resources::Database::Get(req.entry).kind))
               continue;
            const uint32_t table_index = req.slot - Luma::Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER;
            if (req.slot >= Luma::Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER && table_index < texture_entries.size())
            {
               texture_entries[table_index] = req.entry;
               has_textures = true;
            }
         }
      };
      add_requests(Luma::Resources::LumaCBuffers::GetRequests());
      add_requests(vs_state.compiled->requests);
      add_requests(ps_state.compiled->requests);
      if (has_textures)
         cached.table = Luma::Resources::Database::D3D12::RegisterTable(texture_entries);
      std::scoped_lock lock(cache->mutex);
      cache->psos.emplace(key, cached);
   }

   // Bind LumaSettings/LumaData and any requested Luma textures on the game's extended root signature
   if (!Luma::Resources::Database::D3D12::BindRequested(call.command_list, false, cached.entries, custom, cached.table))
      return false;

   Hooks::Scope::Guard scope;
   std::array<D3D12_RESOURCE_BARRIER, 2> barriers = {};
   UINT barrier_count = 0;
   for (UINT slot = 0; slot < target_count; ++slot)
   {
      const auto before_state = Luma::Resources::Database::D3D12::GetManagedState(device.Get(), targets[slot].entry);
      if (before_state != D3D12_RESOURCE_STATE_RENDER_TARGET)
         barriers[barrier_count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resources[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before_state, D3D12_RESOURCE_STATE_RENDER_TARGET}};
   }
   if (barrier_count)
      call.command_list->ResourceBarrier(barrier_count, barriers.data());

   const D3D12_VIEWPORT vp = {0.f, 0.f, float(viewport_size.x), float(viewport_size.y), 0.f, 1.f};
   const D3D12_RECT scissor = {0, 0, LONG(viewport_size.x), LONG(viewport_size.y)};
   call.command_list->OMSetRenderTargets(target_count, rtvs.data(), FALSE, nullptr);
   call.command_list->RSSetViewports(1, &vp);
   call.command_list->RSSetScissorRects(1, &scissor);
   call.command_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   call.command_list->SetPipelineState(cached.pso.Get());
   call.command_list->DrawInstanced(4, 1, 0, 0);
#if DEVELOPMENT
   if (Trace::Capture::IsCapturing())
      Trace::Capture::D3D12::AddFullscreenPass(call.command_list, *vs_entry, *vs_state.compiled, *ps_entry, *ps_state.compiled, resources[0], target_format, vp, scissor,
         resources[1], second_target.format);
   if (Trace::Readback::IsArmed())
   {
      const std::array formats = {target_format, second_target.format};
      Trace::Readback::D3D12::ReadAfterLumaPass(call.command_list, Luma::Resources::Database::Get(*ps_entry).name, std::span(resources.data(), target_count),
         std::span(formats.data(), target_count), ps_state.compiled->requests);
   }
#endif

   constexpr D3D12_RESOURCE_STATES after_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   for (UINT slot = 0; slot < target_count; ++slot)
   {
      barriers[slot] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {resources[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, after_state}};
   }
   call.command_list->ResourceBarrier(target_count, barriers.data());
   for (UINT slot = 0; slot < target_count; ++slot)
      Luma::Resources::Database::D3D12::SetManagedState(device.Get(), targets[slot].entry, after_state);

   Luma::Resources::Database::D3D12::RestoreListState(call.command_list);
   Luma::Draw::D3D12::Restore(call.command_list);
   return true;
}

bool Game::Effects::SR::Draw(const Game::D3D12::Call& call, const DrawOverrides& overrides)
{
   // The scene inputs are tagged by now: FG copies its own, even with SR off (the game's TAA and FG)
   Luma::Effects::FG::CaptureInputs(call.command_list, overrides.dynamic_resolution.value_or(false));
   return Luma::Effects::SR::Draw(call.command_list, overrides);
}

void Game::RunOriginal(const Game::D3D12::Call& call)
{
   ID3D12GraphicsCommandList* command_list = call.command_list;
   // The variant bound reads Luma's cbuffers: they're bound first, as for a call that runs untouched
   const bool compute = call.dispatch != nullptr;
   if (const Luma::Shaders::Variants::D3D12::Built* built = Luma::Shaders::Variants::D3D12::GetBound(command_list))
      Luma::Resources::Database::D3D12::BindRequested(command_list, compute, built->entries);
   Hooks::Scope::Guard scope;
   const auto indirect = [&](const D3D12::IndirectArguments& arguments) {
      command_list->ExecuteIndirect(arguments.signature, arguments.max_count, arguments.arguments, arguments.arguments_offset, arguments.count_buffer, arguments.count_offset);
   };
   if (const D3D12::DispatchCall* dispatch = call.dispatch)
   {
      if (dispatch->indirect_call)
         indirect(dispatch->indirect);
      else
         command_list->Dispatch(dispatch->x, dispatch->y, dispatch->z);
      return;
   }
   const D3D12::DrawCall& draw = *call.draw;
   switch (draw.function)
   {
   case D3D12::DrawFunction::DrawInstanced: command_list->DrawInstanced(draw.vertex_or_index_count, draw.instance_count, draw.start_vertex_or_index, draw.start_instance); break;
   case D3D12::DrawFunction::DrawIndexedInstanced:
      command_list->DrawIndexedInstanced(draw.vertex_or_index_count, draw.instance_count, draw.start_vertex_or_index, draw.base_vertex, draw.start_instance);
      break;
   case D3D12::DrawFunction::DispatchMesh:
      if (Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList6> list6; SUCCEEDED(command_list->QueryInterface(IID_PPV_ARGS(&list6))))
         list6->DispatchMesh(draw.mesh_groups[0], draw.mesh_groups[1], draw.mesh_groups[2]);
      break;
   case D3D12::DrawFunction::ExecuteIndirect: indirect(draw.indirect); break;
   }
}
} // namespace Game
} // namespace Luma
