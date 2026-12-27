#include "Draw/D3D12/D3D12Draw.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include <wrl/client.h>

#include "Game/Game.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12RootSignatures.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Format.hpp"
#include "Utils/Hash.hpp"

#include "Trace/Trace.hpp"
#if DEVELOPMENT
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Trace/D3D12/D3D12Readback.hpp"
#include "Trace/ResourceReadback.hpp"
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Draw {
namespace D3D12 {
namespace {

std::atomic<uint32_t> cached_rtv_increment = 0;

struct RecordedGraphicsBindings
{
   ID3D12RootSignature* root_signature = nullptr;
   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> render_targets = {};
   UINT render_target_count = 0;
   D3D12_CPU_DESCRIPTOR_HANDLE depth = {};
   bool has_depth = false;
   std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports = {};
   UINT viewport_count = 0;
   std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors = {};
   UINT scissor_count = 0;
   D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
};

struct CopyPipelineEntry
{
   ID3D12RootSignature* root_signature = nullptr;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   bool scale = false;
   std::unique_ptr<Hooks::Lifetime::D3D12::RetainedObject> object;
};

struct CopyState
{
   std::mutex mutex; // Never held with another
   bool released = false;
   ComPtr<ID3D12DescriptorHeap> rtv_heap;
   std::shared_ptr<const Shaders::CompiledShader> copy_vs;
   std::shared_ptr<const Shaders::CompiledShader> copy_ps;
   std::shared_ptr<const Shaders::CompiledShader> scale_vs;
   std::shared_ptr<const Shaders::CompiledShader> scale_ps;
   std::vector<CopyPipelineEntry> pipelines;
};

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
   Hooks::Lifetime::D3D12::RetainedObject pso;
   ComPtr<ID3D12RootSignature> root_signature;
   std::vector<uint32_t> entries;
   uint32_t table = Luma::Resources::Database::D3D12::NO_TABLE;
};

struct FullscreenPsoCache
{
   std::mutex mutex; // Before a retained PSO mutex.
   uint64_t generation = 0;
   std::unordered_map<FullscreenPsoKey, std::shared_ptr<FullscreenCachedPso>, FullscreenPsoKeyHash> psos;
};

constexpr UINT COMPUTE_OUTPUTS = std::tuple_size_v<decltype(ComputePass::outputs)>;

struct ComputeCachedPso
{
   std::shared_ptr<const Shaders::CompiledShader> shader;
   Hooks::Lifetime::D3D12::RetainedObject pso;
   std::vector<uint32_t> entries;
   uint32_t table = Luma::Resources::Database::D3D12::NO_TABLE;
};

struct ComputeCache
{
   std::mutex mutex; // Before a retained PSO mutex.
   ComPtr<ID3D12RootSignature> root;
   bool root_failed = false;
   std::unordered_map<uint64_t, std::shared_ptr<ComputeCachedPso>> psos;
};

CopyState* GetOrCreateCopyState(ID3D12Device* device)
{
   return Hooks::Lifetime::GetOrCreateState<CopyState>(device, [] { return new CopyState(); });
}

std::shared_ptr<const Shaders::CompiledShader> GetCompiled(ID3D12Device* device, uint64_t name_hash)
{
   const std::optional<uint32_t> index = Resources::Database::Find(name_hash);
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device);
   return index && store ? Resources::Database::GetShader(*store, *index).compiled : nullptr;
}

ID3D12PipelineState* GetCopyPipeline(ID3D12GraphicsCommandList* command_list, ID3D12Device* device, CopyState& copy, ID3D12RootSignature* root_signature, DXGI_FORMAT format,
   bool scale)
{
   std::shared_ptr<const Shaders::CompiledShader> vertex_shader = GetCompiled(device, scale ? "Scale_VS"_h : "Copy_VS"_h);
   std::shared_ptr<const Shaders::CompiledShader> pixel_shader = GetCompiled(device, scale ? "Scale_Table_PS"_h : "Copy_Table_PS"_h);
   if (!vertex_shader || !pixel_shader)
      return nullptr;
   std::scoped_lock lock(copy.mutex);
   if (copy.released)
      return nullptr;
   if (!copy.rtv_heap)
   {
      Hooks::Scope::Guard scope;
      const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
      if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&copy.rtv_heap))))
         return nullptr;
   }
   auto& cached_vs = scale ? copy.scale_vs : copy.copy_vs;
   auto& cached_ps = scale ? copy.scale_ps : copy.copy_ps;
   if (cached_vs != vertex_shader || cached_ps != pixel_shader)
   {
      std::erase_if(copy.pipelines, [scale](const CopyPipelineEntry& entry) { return entry.scale == scale; });
      cached_vs = std::move(vertex_shader);
      cached_ps = std::move(pixel_shader);
   }
   for (const CopyPipelineEntry& entry : copy.pipelines)
   {
      if (entry.root_signature == root_signature && entry.format == format && entry.scale == scale)
         return static_cast<ID3D12PipelineState*>(Hooks::Lifetime::D3D12::Reference(command_list, *entry.object));
   }
   D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
   desc.pRootSignature = root_signature;
   desc.VS = {cached_vs->bytecode.data(), cached_vs->bytecode.size()};
   desc.PS = {cached_ps->bytecode.data(), cached_ps->bytecode.size()};
   desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
   desc.SampleMask = UINT_MAX;
   desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, D3D12_DEFAULT_DEPTH_BIAS, D3D12_DEFAULT_DEPTH_BIAS_CLAMP,
      D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS, TRUE, FALSE, FALSE, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
   desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   desc.NumRenderTargets = 1;
   desc.RTVFormats[0] = format;
   desc.SampleDesc = {1, 0};
   ComPtr<ID3D12PipelineState> pipeline;
   {
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline))))
         Log::Warning("Draw: Luma's D3D12 {} pass couldn't be made for {}", scale ? "scale" : "copy", Utils::Format::GetName(format));
   }
   CopyPipelineEntry& entry = copy.pipelines.emplace_back(root_signature, format, scale, std::make_unique<Hooks::Lifetime::D3D12::RetainedObject>());
   Hooks::Lifetime::D3D12::Replace(*entry.object, std::move(pipeline));
   return static_cast<ID3D12PipelineState*>(Hooks::Lifetime::D3D12::Reference(command_list, *entry.object));
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   D3D12_RESOURCE_BARRIER barrier = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
   barrier.Transition = {resource, subresource, before, after};
   return barrier;
}

DXGI_FORMAT GetCopyFormat(DXGI_FORMAT format)
{
   using namespace Utils::Format::DXGI;
   const DXGI_FORMAT typed = IsTypeless(format) ? GetDefaultTyped(format) : format;
   if (typed == DXGI_FORMAT_UNKNOWN || IsDepthStencil(typed) || IsBlockCompressed(typed))
      return DXGI_FORMAT_UNKNOWN;
   const Encoding encoding = GetEncoding(typed);
   return encoding == Encoding::Uint || encoding == Encoding::Sint || encoding == Encoding::Other ? DXGI_FORMAT_UNKNOWN : typed;
}

bool DrawTextureCopy(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, ID3D12Resource* source, const CopyOptions& options, bool scale)
{
   if (!command_list || !destination || !source)
      return false;
   const RecordedGraphicsBindings* state = Hooks::Lifetime::GetState<RecordedGraphicsBindings>(command_list);
   if (command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !state || !state->root_signature)
      return false;
   const D3D12_RESOURCE_DESC destination_desc = destination->GetDesc();
   const D3D12_RESOURCE_DESC source_desc = source->GetDesc();
   const auto single = [](const D3D12_RESOURCE_DESC& desc, UINT subresource) {
      return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1 && subresource < desc.MipLevels;
   };
   if (!single(destination_desc, options.destination_subresource) || !single(source_desc, options.source_subresource) ||
      !(destination_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
      return false;
   const DXGI_FORMAT target_format = GetCopyFormat(destination_desc.Format);
   const DXGI_FORMAT source_format = GetCopyFormat(source_desc.Format);
   if (target_format == DXGI_FORMAT_UNKNOWN || source_format == DXGI_FORMAT_UNKNOWN)
      return false;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return false;
   CopyState* copy = GetOrCreateCopyState(device.Get());
   ID3D12PipelineState* pipeline = copy ? GetCopyPipeline(command_list, device.Get(), *copy, state->root_signature, target_format, scale) : nullptr;
   if (!pipeline)
      return false;
   D3D12_SHADER_RESOURCE_VIEW_DESC source_view = {source_format, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
   source_view.Texture2D = {options.source_subresource, 1};
   if (!Resources::Database::D3D12::BindCopySource(command_list, source, &source_view))
      return false;

   const UINT dst_width = UINT(std::max<UINT64>(destination_desc.Width >> options.destination_subresource, 1));
   const UINT dst_height = std::max<UINT>(destination_desc.Height >> options.destination_subresource, 1);

   Hooks::Scope::Guard scope;
   {
      std::scoped_lock lock(copy->mutex);
      if (copy->released || !copy->rtv_heap)
         return false;
      std::array<D3D12_RESOURCE_BARRIER, 2> to_draw = {};
      UINT barrier_count = 0;
      if (options.source_state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
         to_draw[barrier_count++] = Transition(source, options.source_subresource, options.source_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
      if (options.destination_state != D3D12_RESOURCE_STATE_RENDER_TARGET)
         to_draw[barrier_count++] = Transition(destination, options.destination_subresource, options.destination_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
      if (barrier_count)
         command_list->ResourceBarrier(barrier_count, to_draw.data());
      D3D12_RENDER_TARGET_VIEW_DESC view = {target_format, D3D12_RTV_DIMENSION_TEXTURE2D};
      view.Texture2D.MipSlice = options.destination_subresource;
      const D3D12_CPU_DESCRIPTOR_HANDLE handle = copy->rtv_heap->GetCPUDescriptorHandleForHeapStart();
      device->CreateRenderTargetView(destination, &view, handle);
      command_list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
   }
   const UINT vp_x = options.viewport_origin.x;
   const UINT vp_y = options.viewport_origin.y;
   const UINT vp_w = options.viewport_size.x ? options.viewport_size.x : dst_width;
   const UINT vp_h = options.viewport_size.y ? options.viewport_size.y : dst_height;
   const D3D12_VIEWPORT viewport = {float(vp_x), float(vp_y), float(vp_w), float(vp_h), 0.f, 1.f};
   const D3D12_RECT scissor = {LONG(vp_x), LONG(vp_y), LONG(vp_x + vp_w), LONG(vp_y + vp_h)};
   command_list->RSSetViewports(1, &viewport);
   command_list->RSSetScissorRects(1, &scissor);
   command_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   command_list->SetPipelineState(pipeline);
   command_list->DrawInstanced(4, 1, 0, 0);
   Trace::Capture::RecordLumaPass(command_list, scale ? "Luma Scale" : "Luma Copy");

   std::array<D3D12_RESOURCE_BARRIER, 2> back = {};
   UINT back_count = 0;
   if (options.source_state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
      back[back_count++] = Transition(source, options.source_subresource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, options.source_state);
   if (options.destination_state != D3D12_RESOURCE_STATE_RENDER_TARGET)
      back[back_count++] = Transition(destination, options.destination_subresource, D3D12_RESOURCE_STATE_RENDER_TARGET, options.destination_state);
   if (back_count)
      command_list->ResourceBarrier(back_count, back.data());

   Restore(command_list);
   return true;
}

// The outputs' UAV table at parameter 0, then Luma's parameters, as a game's signature Luma extended
ID3D12RootSignature* GetComputeRoot(ID3D12Device* device, ComputeCache& cache)
{
   if (cache.root || cache.root_failed)
      return cache.root.Get();
   cache.root_failed = true;
   const HMODULE module = GetModuleHandleW(L"d3d12.dll");
   const auto serialize = module ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(module, "D3D12SerializeRootSignature")) : nullptr;
   const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, COMPUTE_OUTPUTS, 0, 0, 0};
   D3D12_ROOT_PARAMETER parameter = {};
   parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   parameter.DescriptorTable = {1, &range};
   parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
   const D3D12_ROOT_SIGNATURE_DESC desc = {1, &parameter, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
   ComPtr<ID3DBlob> blob;
   if (!serialize || FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
      return nullptr;
   const std::span game_blob(static_cast<const uint8_t*>(blob->GetBufferPointer()), blob->GetBufferSize());
   const Shaders::RootSignatures::D3D12::Extended extended = Shaders::RootSignatures::D3D12::Extend(game_blob);
   if (extended.blob.empty() || !extended.table)
      return nullptr;
   ComPtr<ID3D12RootSignature> root;
   {
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateRootSignature(0, extended.blob.data(), extended.blob.size(), IID_PPV_ARGS(&root))))
         return nullptr;
   }
   Shaders::Database::D3D12::TrackRootSignature(game_blob, root.Get(), extended.luma_parameter, extended.table, extended.static_samplers);
   cache.root = std::move(root);
   cache.root_failed = false;
   return cache.root.Get();
}

} // namespace

void RecordRootSignature(ID3D12GraphicsCommandList* command_list, ID3D12RootSignature* root_signature)
{
   if (RecordedGraphicsBindings* state = command_list ? Hooks::Lifetime::GetOrCreateStateCached<RecordedGraphicsBindings>(command_list) : nullptr)
      state->root_signature = root_signature;
}

void RecordRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil)
{
   RecordedGraphicsBindings* state = command_list ? Hooks::Lifetime::GetOrCreateStateCached<RecordedGraphicsBindings>(command_list) : nullptr;
   if (!state)
      return;
   count = render_targets ? std::min<UINT>(count, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) : 0;
   uint32_t increment = cached_rtv_increment.load(std::memory_order_relaxed);
   if (single_range && count > 1 && !increment)
   {
      ComPtr<ID3D12Device> device;
      if (SUCCEEDED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      {
         increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
         cached_rtv_increment.store(increment, std::memory_order_relaxed);
      }
   }
   for (UINT i = 0; i < count; i++)
      state->render_targets[i] = single_range ? D3D12_CPU_DESCRIPTOR_HANDLE{SIZE_T(render_targets->ptr + i * increment)} : render_targets[i];
   state->render_target_count = count;
   state->has_depth = depth_stencil != nullptr;
   state->depth = depth_stencil ? *depth_stencil : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

void RecordViewports(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_VIEWPORT* viewports)
{
   RecordedGraphicsBindings* state = command_list ? Hooks::Lifetime::GetOrCreateStateCached<RecordedGraphicsBindings>(command_list) : nullptr;
   if (!state || !viewports)
      return;
   const UINT clamped = std::min<UINT>(count, UINT(state->viewports.size()));
   state->viewport_count = clamped;
   std::copy_n(viewports, clamped, state->viewports.begin());
}

void RecordScissorRects(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RECT* rects)
{
   RecordedGraphicsBindings* state = command_list ? Hooks::Lifetime::GetOrCreateStateCached<RecordedGraphicsBindings>(command_list) : nullptr;
   if (!state || !rects)
      return;
   const UINT clamped = std::min<UINT>(count, UINT(state->scissors.size()));
   state->scissor_count = clamped;
   std::copy_n(rects, clamped, state->scissors.begin());
}

void RecordTopology(ID3D12GraphicsCommandList* command_list, D3D12_PRIMITIVE_TOPOLOGY topology)
{
   if (RecordedGraphicsBindings* state = command_list ? Hooks::Lifetime::GetOrCreateStateCached<RecordedGraphicsBindings>(command_list) : nullptr)
      state->topology = topology;
}

void ForgetList(ID3D12GraphicsCommandList* command_list)
{
   if (RecordedGraphicsBindings* state = command_list ? Hooks::Lifetime::GetOrCreateStateCached<RecordedGraphicsBindings>(command_list) : nullptr)
      *state = {};
}

std::optional<D3D12_VIEWPORT> GetViewport(ID3D12GraphicsCommandList* command_list, UINT index)
{
   const RecordedGraphicsBindings* state = command_list ? Hooks::Lifetime::GetState<RecordedGraphicsBindings>(command_list) : nullptr;
   if (!state || index >= state->viewport_count)
      return std::nullopt;
   return state->viewports[index];
}

void Restore(ID3D12GraphicsCommandList* command_list)
{
   if (!command_list)
      return;
   if (const RecordedGraphicsBindings* state = Hooks::Lifetime::GetState<RecordedGraphicsBindings>(command_list))
   {
      command_list->OMSetRenderTargets(state->render_target_count, state->render_target_count ? state->render_targets.data() : nullptr, FALSE,
         state->has_depth ? &state->depth : nullptr);
      if (state->viewport_count)
         command_list->RSSetViewports(state->viewport_count, state->viewports.data());
      if (state->scissor_count)
         command_list->RSSetScissorRects(state->scissor_count, state->scissors.data());
      if (state->topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)
         command_list->IASetPrimitiveTopology(state->topology);
   }
   Shaders::Variants::D3D12::RestorePipeline(command_list);
}

bool Copy(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, ID3D12Resource* source, const CopyOptions& options)
{
   return DrawTextureCopy(command_list, destination, source, options, false);
}

bool Scale(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, ID3D12Resource* source, const CopyOptions& options)
{
   return DrawTextureCopy(command_list, destination, source, options, true);
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   if (Resources::Bindings::GetOptions().track_compute)
      ReleaseComputeDeviceObjects(device);
   if (CopyState* copy = Hooks::Lifetime::GetState<CopyState>(device))
   {
      std::scoped_lock lock(copy->mutex);
      copy->released = true;
      copy->rtv_heap.Reset();
      copy->pipelines.clear();
   }
   // Holds the PSOs and root signatures made on this device
   if (FullscreenPsoCache* cache = Hooks::Lifetime::GetState<FullscreenPsoCache>(device))
   {
      std::scoped_lock lock(cache->mutex);
      cache->psos.clear();
   }
   if (ComputeCache* cache = Hooks::Lifetime::GetState<ComputeCache>(device))
   {
      std::scoped_lock lock(cache->mutex);
      cache->psos.clear();
      cache->root.Reset();
      cache->root_failed = false;
   }
}

bool DrawFullscreen(ID3D12GraphicsCommandList* command_list, const FullscreenPass& pass)
{
   if (!command_list || pass.viewport_size.x == 0 || pass.viewport_size.y == 0)
      return false;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))) || !device)
      return false;

   const Luma::Shaders::Variants::D3D12::BoundPipeline bound = Luma::Shaders::Variants::D3D12::GetBoundPipeline(command_list);
   ID3D12RootSignature* root_sig = bound.tracked ? bound.tracked->root_signature.Get() : nullptr;
   if (!root_sig)
      return false;

   const std::optional<uint32_t> vs_entry = Luma::Resources::Database::Find(pass.shaders.vertex_shader);
   const std::optional<uint32_t> ps_entry = Luma::Resources::Database::Find(pass.shaders.pixel_shader);
   if (!vs_entry || !ps_entry)
      return false;
   const std::shared_ptr<Luma::Shaders::Store> store = Luma::Shaders::GetStore(device.Get());
   if (!store)
      return false;
   const auto [vs_state, ps_state, generation] = Resources::Database::GetShaderPair(*store, *vs_entry, *ps_entry);
   if (pass.expected_generation && generation != *pass.expected_generation)
      return false;
   if (!vs_state || !ps_state || vs_state->bytecode.empty() || ps_state->bytecode.empty())
      return false;

   const std::array targets = {pass.target, pass.second_target};
   const UINT target_count = pass.second_target.entry ? 2u : 1u;
   // The targets are the entries' own textures (GetTexture), whatever is tagged as the entries this frame
   std::array<ID3D12Resource*, 2> resources = {};
   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2> rtvs = {};
   std::array<D3D12_RESOURCE_STATES, 2> before_states = {};
   for (UINT slot = 0; slot < target_count; ++slot)
   {
      const std::optional<Luma::Resources::Database::D3D12::Texture> texture = Luma::Resources::Database::FindTexture(device.Get(), targets[slot].entry);
      if (!texture || !texture->rtv.ptr || targets[slot].format == DXGI_FORMAT_UNKNOWN)
         return false;
      resources[slot] = Luma::Resources::Database::D3D12::ReferenceTexture(command_list, targets[slot].entry);
      rtvs[slot] = texture->rtv;
      before_states[slot] = texture->state;
      if (resources[slot] != texture->resource.Get())
         return false;
   }
   if (resources[0] == resources[1])
      return false;

   FullscreenPsoCache* cache = Hooks::Lifetime::GetOrCreateStateCached<FullscreenPsoCache>(device.Get());
   if (!cache)
      return false;

   const FullscreenPsoKey key = {root_sig, pass.shaders.vertex_shader, pass.shaders.pixel_shader, pass.target.format,
      target_count == 2 ? pass.second_target.format : DXGI_FORMAT_UNKNOWN, generation};
   std::shared_ptr<FullscreenCachedPso> cached;
   {
      std::scoped_lock lock(cache->mutex);
      if (generation > cache->generation)
      {
         cache->psos.clear();
         cache->generation = generation;
      }
      if (const auto it = cache->psos.find(key); it != cache->psos.end())
         cached = it->second;
   }
   if (!cached)
   {
      cached = std::make_shared<FullscreenCachedPso>();
      cached->root_signature = root_sig;
      ComPtr<ID3D12PipelineState> pipeline;
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = root_sig;
      desc.VS = {vs_state->bytecode.data(), vs_state->bytecode.size()};
      desc.PS = {ps_state->bytecode.data(), ps_state->bytecode.size()};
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
      if (const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)); FAILED(hr))
      {
         static std::atomic_flag logged;
         if (!logged.test_and_set(std::memory_order_relaxed))
            Log::Warning("DrawFullscreen: CreateGraphicsPipelineState failed (0x{:08X}) for ps 0x{:016X} format {}", uint32_t(hr), pass.shaders.pixel_shader, uint32_t(pass.target.format));
         return false;
      }
      Resources::Database::D3D12::NamePipeline(pipeline.Get(), pass.shaders.pixel_shader);
      Luma::Resources::Database::D3D12::TextureEntriesBySlot texture_entries;
      texture_entries.fill(UINT32_MAX);
      bool has_textures = false;
      const auto add_requests = [&](const std::vector<Luma::Shaders::Request>& requests) {
         for (const Luma::Shaders::Request& req : requests)
         {
            if (!std::ranges::contains(cached->entries, req.entry))
               cached->entries.push_back(req.entry);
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
      add_requests(vs_state->requests);
      add_requests(ps_state->requests);
      if (has_textures)
      {
         cached->table = Luma::Resources::Database::D3D12::RegisterTable(texture_entries);
         if (cached->table == Luma::Resources::Database::D3D12::NO_TABLE)
            return false;
      }
      Hooks::Lifetime::D3D12::Replace(cached->pso, std::move(pipeline));
      std::scoped_lock lock(cache->mutex);
      if (cache->generation == generation)
         cached = cache->psos.emplace(key, cached).first->second;
   }

   auto* const pipeline = static_cast<ID3D12PipelineState*>(Hooks::Lifetime::D3D12::Reference(command_list, cached->pso));
   if (!pipeline)
      return false;

   if (!Luma::Resources::Database::D3D12::BindRequested(command_list, false, cached->entries, pass.shaders.custom, cached->table))
      return false;

   Hooks::Scope::Guard scope;
   std::array<D3D12_RESOURCE_BARRIER, 2> barriers = {};
   UINT barrier_count = 0;
   for (UINT slot = 0; slot < target_count; ++slot)
   {
      const D3D12_RESOURCE_STATES before_state = before_states[slot];
      if (before_state != D3D12_RESOURCE_STATE_RENDER_TARGET)
         barriers[barrier_count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resources[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before_state, D3D12_RESOURCE_STATE_RENDER_TARGET}};
   }
   if (barrier_count)
      command_list->ResourceBarrier(barrier_count, barriers.data());

   const D3D12_VIEWPORT vp = {0.f, 0.f, float(pass.viewport_size.x), float(pass.viewport_size.y), 0.f, 1.f};
   const D3D12_RECT scissor = {0, 0, LONG(pass.viewport_size.x), LONG(pass.viewport_size.y)};
   command_list->OMSetRenderTargets(target_count, rtvs.data(), FALSE, nullptr);
   command_list->RSSetViewports(1, &vp);
   command_list->RSSetScissorRects(1, &scissor);
   command_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   command_list->SetPipelineState(pipeline);
   command_list->DrawInstanced(4, 1, 0, 0);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordFullscreenPass(command_list, pass.shaders.name.empty() ? Resources::Database::Get(*ps_entry).name : pass.shaders.name, *vs_entry,
      *vs_state, *ps_entry, *ps_state, resources[0], pass.target.format, vp, scissor, resources[1], pass.second_target.format);
   if (Trace::Readback::IsArmed())
   {
      const std::array formats = {pass.target.format, pass.second_target.format};
      Trace::Readback::D3D12::ReadAfterLumaPass(command_list, Luma::Resources::Database::Get(*ps_entry).name, std::span(resources.data(), target_count),
         std::span(formats.data(), target_count), ps_state->requests);
   }
#endif

   constexpr D3D12_RESOURCE_STATES AFTER_STATE = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   for (UINT slot = 0; slot < target_count; ++slot)
   {
      barriers[slot] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {resources[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, AFTER_STATE}};
   }
   command_list->ResourceBarrier(target_count, barriers.data());
   for (UINT slot = 0; slot < target_count; ++slot)
      Luma::Resources::Database::SetState(device.Get(), targets[slot].entry, AFTER_STATE);

   Luma::Resources::Database::D3D12::RestoreListState(command_list);
   Luma::Draw::D3D12::Restore(command_list);
   return true;
}

bool DispatchCompute(ID3D12GraphicsCommandList* command_list, const ComputePass& pass)
{
   const UINT output_count = pass.outputs[1] ? 2u : 1u;
   if (!command_list || !pass.outputs[0] || !pass.groups.x || !pass.groups.y)
      return false;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))) || !device)
      return false;
   ID3D12DescriptorHeap* const heap = Resources::Database::D3D12::GetBoundHeap(command_list);
   const std::optional<uint32_t> entry = Resources::Database::Find(pass.shader);
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device.Get());
   if (!heap || !entry || !store)
      return false;
   if (pass.expected_generation && Resources::Database::GetGeneration(device.Get()) != pass.expected_generation)
      return false;
   const std::shared_ptr<const Shaders::CompiledShader> shader = Resources::Database::GetShader(*store, *entry).compiled;
   if (!shader || shader->bytecode.empty())
      return false;

   std::array<ID3D12Resource*, COMPUTE_OUTPUTS> resources = {};
   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, COMPUTE_OUTPUTS> views = {};
   std::array<D3D12_RESOURCE_STATES, COMPUTE_OUTPUTS> before_states = {};
   for (UINT slot = 0; slot < output_count; ++slot)
   {
      const std::optional<Resources::Database::D3D12::Texture> texture = Resources::Database::FindTexture(device.Get(), pass.outputs[slot]);
      if (!texture || !texture->uav.ptr)
         return false;
      resources[slot] = Resources::Database::D3D12::ReferenceTexture(command_list, pass.outputs[slot]);
      views[slot] = texture->uav;
      before_states[slot] = texture->state;
      if (resources[slot] != texture->resource.Get())
         return false;
   }
   if (resources[0] == resources[1])
      return false;

   ComputeCache* cache = Hooks::Lifetime::GetOrCreateStateCached<ComputeCache>(device.Get());
   if (!cache)
      return false;
   ID3D12RootSignature* root = nullptr;
   std::shared_ptr<ComputeCachedPso> cached;
   {
      std::scoped_lock lock(cache->mutex);
      root = GetComputeRoot(device.Get(), *cache);
      if (!root)
         return false;
      if (const auto it = cache->psos.find(pass.shader); it != cache->psos.end() && it->second->shader == shader)
         cached = it->second;
   }
   if (!cached)
   {
      auto built = std::make_shared<ComputeCachedPso>();
      built->shader = shader;
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = root;
      desc.CS = {shader->bytecode.data(), shader->bytecode.size()};
      ComPtr<ID3D12PipelineState> pipeline;
      {
         Hooks::Scope::Guard scope;
         if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline))))
            return false;
      }
      Resources::Database::D3D12::NamePipeline(pipeline.Get(), pass.shader);
      Resources::Database::D3D12::TextureEntriesBySlot texture_entries;
      texture_entries.fill(UINT32_MAX);
      bool has_textures = false;
      const std::vector<Shaders::Request> luma_requests = Resources::LumaCBuffers::GetRequests();
      for (const std::vector<Shaders::Request>* requests : {&luma_requests, &shader->requests})
      {
         for (const Shaders::Request& request : *requests)
         {
            if (!std::ranges::contains(built->entries, request.entry))
               built->entries.push_back(request.entry);
            const uint32_t table_index = request.slot - Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER;
            if (Resources::Database::IsTexture(Resources::Database::Get(request.entry).kind) && request.slot >= Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER &&
               table_index < texture_entries.size())
            {
               texture_entries[table_index] = request.entry;
               has_textures = true;
            }
         }
      }
      if (has_textures && (built->table = Resources::Database::D3D12::RegisterTable(texture_entries)) == Resources::Database::D3D12::NO_TABLE)
         return false;
      Hooks::Lifetime::D3D12::Replace(built->pso, std::move(pipeline));
      std::scoped_lock lock(cache->mutex);
      cached = cache->psos.insert_or_assign(pass.shader, std::move(built)).first->second;
   }
   auto* const pipeline = static_cast<ID3D12PipelineState*>(Hooks::Lifetime::D3D12::Reference(command_list, cached->pso));
   const std::optional<Resources::HeapTail::D3D12::RingRange> range = pipeline ? Resources::HeapTail::D3D12::AllocateRing(command_list, heap, COMPUTE_OUTPUTS) : std::nullopt;
   if (!range)
      return false;
   {
      Hooks::Scope::Guard scope;
      for (UINT slot = 0; slot < COMPUTE_OUTPUTS; ++slot)
      {
         const D3D12_CPU_DESCRIPTOR_HANDLE destination = {range->cpu.ptr + SIZE_T(slot) * range->increment};
         if (slot < output_count)
            device->CopyDescriptorsSimple(1, destination, views[slot], D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
         else
         {
            D3D12_UNORDERED_ACCESS_VIEW_DESC null_view = {.Format = DXGI_FORMAT_R32_FLOAT, .ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D};
            device->CreateUnorderedAccessView(nullptr, nullptr, &null_view, destination);
         }
      }
      command_list->SetComputeRootSignature(root);
   }
   Resources::Database::D3D12::SetPassRootSignature(command_list, true, root);
   if (!Resources::Database::D3D12::BindRequested(command_list, true, cached->entries, pass.custom, cached->table))
   {
      Resources::Database::D3D12::RestoreListState(command_list);
      return false;
   }

   Hooks::Scope::Guard scope;
   std::array<D3D12_RESOURCE_BARRIER, COMPUTE_OUTPUTS> barriers = {};
   UINT barrier_count = 0;
   for (UINT slot = 0; slot < output_count; ++slot)
   {
      if (before_states[slot] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
         barriers[barrier_count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resources[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before_states[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS}};
   }
   if (barrier_count)
      command_list->ResourceBarrier(barrier_count, barriers.data());
   command_list->SetComputeRootDescriptorTable(0, range->gpu);
   command_list->SetPipelineState(pipeline);
   command_list->Dispatch(pass.groups.x, pass.groups.y, 1);
   Trace::Capture::RecordLumaPass(command_list, pass.name.empty() ? Resources::Database::Get(*entry).name : pass.name, ShaderStage::Compute);

   constexpr D3D12_RESOURCE_STATES AFTER_STATE = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   for (UINT slot = 0; slot < output_count; ++slot)
   {
      barriers[slot] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {resources[slot], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, AFTER_STATE}};
   }
   command_list->ResourceBarrier(output_count, barriers.data());
   for (UINT slot = 0; slot < output_count; ++slot)
      Resources::Database::SetState(device.Get(), pass.outputs[slot], AFTER_STATE);

   Resources::Database::D3D12::RestoreListState(command_list);
   Shaders::Variants::D3D12::RestorePipeline(command_list);
   return true;
}
} // namespace D3D12

void RunOriginal(const Game::D3D12::Call& call)
{
   ID3D12GraphicsCommandList* command_list = call.command_list;
   // The variant bound reads Luma's cbuffers: they're bound first, as for a call that runs untouched
   const bool compute = call.dispatch != nullptr;
   if (const Shaders::Variants::D3D12::Built* built = Shaders::Variants::D3D12::GetBound(command_list))
      Resources::Database::D3D12::BindRequested(command_list, compute, built->entries);
   Hooks::Scope::Guard scope;
   const auto indirect = [&](const Game::D3D12::IndirectArguments& arguments) {
      command_list->ExecuteIndirect(arguments.signature, arguments.max_count, arguments.arguments, arguments.arguments_offset, arguments.count_buffer, arguments.count_offset);
   };
   if (const Game::D3D12::DispatchCall* dispatch = call.dispatch)
   {
      if (dispatch->indirect_call)
         indirect(dispatch->indirect);
      else
         command_list->Dispatch(dispatch->x, dispatch->y, dispatch->z);
      return;
   }
   const Game::D3D12::DrawCall& draw = *call.draw;
   switch (draw.function)
   {
   case Game::D3D12::DrawFunction::DrawInstanced: command_list->DrawInstanced(draw.vertex_or_index_count, draw.instance_count, draw.start_vertex_or_index, draw.start_instance); break;
   case Game::D3D12::DrawFunction::DrawIndexedInstanced:
      command_list->DrawIndexedInstanced(draw.vertex_or_index_count, draw.instance_count, draw.start_vertex_or_index, draw.base_vertex, draw.start_instance);
      break;
   case Game::D3D12::DrawFunction::DispatchMesh:
      if (Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList6> list6; SUCCEEDED(command_list->QueryInterface(IID_PPV_ARGS(&list6))))
         list6->DispatchMesh(draw.mesh_groups[0], draw.mesh_groups[1], draw.mesh_groups[2]);
      break;
   case Game::D3D12::DrawFunction::ExecuteIndirect: indirect(draw.indirect); break;
   }
}
} // namespace Draw
} // namespace Luma
