#include "Display/D3D12/D3D12Composition.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/ShaderStore.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/Trace.hpp"
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Utils/Hash.hpp"
#endif
#include "Utils/Debug.hpp"
#include "Display/D3D12/D3D12Fence.hpp"
#include "Log/Log.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Display {
namespace Composition {
namespace D3D12 {

// Reuse each in-flight frame's allocator, descriptors and cbuffers only after its fence passes.
constexpr uint32_t FRAMES = 3;
// t0 the game's image, t1 the UI, t2 to t8 the debug draw's (Luma_DisplayComposition.ps_5_0.hlsl)
constexpr uint32_t VIEWS = 9;
constexpr uint32_t CBUFFER_SLICE = 4 * D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT * 4;

struct FrameSlot
{
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12PipelineState> pipeline;
   ComPtr<ID3D12RootSignature> signature;
   uint64_t fence_value = 0;
};

struct Pipeline
{
   std::shared_ptr<const Shaders::CompiledShader> vertex_shader;
   std::shared_ptr<const Shaders::CompiledShader> pixel_shader;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   ComPtr<ID3D12RootSignature> signature;
   ComPtr<ID3D12PipelineState> state;
   std::vector<uint32_t> cbuffers;
};

struct Renderer
{
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   std::array<FrameSlot, FRAMES> frames;
   uint32_t frame = 0;
   ComPtr<ID3D12GraphicsCommandList> command_list;
   ComPtr<ID3D12Fence> fence;
   uint64_t fence_value = 0;
   HANDLE event = nullptr;
   bool submission_failed = false;
   ComPtr<ID3D12DescriptorHeap> views; // Shader visible, VIEWS per frame
   ComPtr<ID3D12DescriptorHeap> targets; // One per frame
   uint32_t view_increment = 0;
   uint32_t target_increment = 0;
   ComPtr<ID3D12Resource> upload; // CBUFFER_SLICE per frame, mapped
   std::byte* upload_data = nullptr;
   Pipeline pipeline;
   Pipeline rejected;
   // The allocator's keys, one per renderer: in place, the copy of the real buffer composition reads; FG's composed hudless image
   uint64_t copy_key = 0;
   uint64_t hudless_key = 0;
   bool failed_logged = false;
};

namespace {

bool Wait(Renderer& renderer, uint64_t value)
{
   if (renderer.submission_failed)
      return false;
   const HRESULT hr = Display::D3D12::WaitForFence(renderer.fence.Get(), value, renderer.event);
   if (FAILED(hr))
      Log::Warning("Display: composition fence failed (0x{:08X})", uint32_t(hr));
   return SUCCEEDED(hr);
}

PFN_D3D12_SERIALIZE_ROOT_SIGNATURE GetSerialize()
{
   // Loaded: the game presents with it
   static const auto SERIALIZE = [] {
      const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
      return d3d12 ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
   }();
   return SERIALIZE;
}

// The views in space 0 (the shader's own registers), its cbuffers at the registers they request, in Luma's space as compiled
bool CreatePipeline(Renderer& renderer, Pipeline& pipeline)
{
   const D3D12_DESCRIPTOR_RANGE range = {.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV, .NumDescriptors = VIEWS};
   std::vector<D3D12_ROOT_PARAMETER> parameters = {{.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
      .DescriptorTable = {1, &range},
      .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL}};
   pipeline.cbuffers.clear();
   const uint32_t space = Resources::Bindings::GetOptions().d3d12_space;
   for (const Shaders::CompiledShader* shader : {pipeline.vertex_shader.get(), pipeline.pixel_shader.get()})
   {
      for (const Shaders::Request& request : shader->requests)
      {
         if (Resources::Database::Get(request.entry).kind != Resources::Database::Kind::ConstantBuffer || std::ranges::contains(pipeline.cbuffers, request.entry))
            continue;
         pipeline.cbuffers.push_back(request.entry);
         parameters.push_back({.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, .Descriptor = {request.slot, space}, .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL});
      }
   }
   ASSERT_ONCE_MSG(pipeline.cbuffers.size() <= 4, "Display composition reads more cbuffers than its slices hold");
   const D3D12_STATIC_SAMPLER_DESC sampler = {
      .Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
      .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
      .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
      .MaxLOD = D3D12_FLOAT32_MAX,
      .ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL,
   };
   const D3D12_ROOT_SIGNATURE_DESC signature_desc = {
      .NumParameters = UINT(parameters.size()),
      .pParameters = parameters.data(),
      .NumStaticSamplers = 1,
      .pStaticSamplers = &sampler,
   };
   ComPtr<ID3DBlob> blob;
   ComPtr<ID3DBlob> errors;
   const PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize = GetSerialize();
   const HRESULT ser_hr = serialize ? serialize(&signature_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors) : E_POINTER;
   const HRESULT create_hr = SUCCEEDED(ser_hr) ? renderer.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&pipeline.signature)) : ser_hr;
   if (FAILED(create_hr))
   {
      Log::Error("Display: composition's D3D12 root signature couldn't be created (hr 0x{:08X}, removed 0x{:08X}){}", uint32_t(create_hr),
         uint32_t(renderer.device->GetDeviceRemovedReason()), errors ? std::string(": ") + static_cast<const char*>(errors->GetBufferPointer()) : "");
      return false;
   }

   D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
   desc.pRootSignature = pipeline.signature.Get();
   desc.VS = {pipeline.vertex_shader->bytecode.data(), pipeline.vertex_shader->bytecode.size()};
   desc.PS = {pipeline.pixel_shader->bytecode.data(), pipeline.pixel_shader->bytecode.size()};
   desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
   desc.SampleMask = UINT_MAX;
   desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE, FALSE, D3D12_DEFAULT_DEPTH_BIAS, D3D12_DEFAULT_DEPTH_BIAS_CLAMP,
      D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS, TRUE, FALSE, FALSE, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
   desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   desc.NumRenderTargets = 1;
   desc.RTVFormats[0] = pipeline.format;
   desc.SampleDesc = {1, 0};
   if (FAILED(renderer.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline.state))))
   {
      Log::Error("Display: composition's D3D12 pipeline couldn't be created for format {}", uint32_t(pipeline.format));
      return false;
   }
   Resources::Database::D3D12::NamePipeline(pipeline.state.Get(), PIXEL_SHADER);
   return true;
}

std::shared_ptr<const Shaders::CompiledShader> GetCompiled(ID3D12Device* device, uint64_t name_hash)
{
   const std::optional<uint32_t> index = Resources::Database::Find(name_hash);
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device);
   return index && store ? Resources::Database::GetShader(*store, *index).compiled : nullptr;
}

// The command slot pins its own PSO and root signature until its fence passes.
const Pipeline* GetPipeline(Renderer& renderer, DXGI_FORMAT format)
{
   auto vertex = GetCompiled(renderer.device.Get(), VERTEX_SHADER);
   auto pixel = GetCompiled(renderer.device.Get(), PIXEL_SHADER);
   Pipeline& current = renderer.pipeline;
   const Pipeline* fallback = current.state && current.format == format ? &current : nullptr;
   const auto matches = [&](const Pipeline& pipeline) {
      return pipeline.format == format && pipeline.vertex_shader == vertex && pipeline.pixel_shader == pixel;
   };
   if (!vertex || !pixel || matches(current) || matches(renderer.rejected))
      return fallback;

   Pipeline candidate = {.vertex_shader = std::move(vertex), .pixel_shader = std::move(pixel), .format = format};
   if (!CreatePipeline(renderer, candidate))
   {
      renderer.rejected = std::move(candidate);
      return fallback;
   }
   renderer.rejected = {};
   current = std::move(candidate);
   return &current;
}

// The copy an in place composition reads, as the real buffer, kept by `command_list` until it has executed (a replaced one too)
ID3D12Resource* GetCopy(Renderer& renderer, ID3D12GraphicsCommandList* command_list, const D3D12_RESOURCE_DESC& desc)
{
   if (!Resources::Allocator::D3D12::Acquire(renderer.device.Get(), renderer.copy_key,
          {.name = "display_composition_source", .width = uint32_t(desc.Width), .height = desc.Height, .format = desc.Format},
          D3D12_RESOURCE_STATE_COMMON))
      return nullptr;
   return Resources::Allocator::D3D12::Reference(command_list, renderer.device.Get(), renderer.copy_key);
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   return {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};
}

// Initialize every declared view kind: null descriptors read as zero.
void WriteNullViews(Renderer& renderer, D3D12_CPU_DESCRIPTOR_HANDLE first)
{
   constexpr std::array<D3D12_SRV_DIMENSION, VIEWS - 1> DIMENSIONS = {D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_SRV_DIMENSION_TEXTURE2DMS,
      D3D12_SRV_DIMENSION_TEXTURE2DARRAY, D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY, D3D12_SRV_DIMENSION_TEXTURE3D, D3D12_SRV_DIMENSION_TEXTURE1D,
      D3D12_SRV_DIMENSION_TEXTURE1DARRAY};
   for (uint32_t i = 0; i < DIMENSIONS.size(); i++)
   {
      const D3D12_SHADER_RESOURCE_VIEW_DESC desc = {.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = DIMENSIONS[i], .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
      renderer.device->CreateShaderResourceView(nullptr, &desc, {first.ptr + SIZE_T(i + 1) * renderer.view_increment});
   }
}
} // namespace

void RendererDeleter::operator()(Renderer* renderer) const
{
   if (!WaitIdle(*renderer) && renderer->device && SUCCEEDED(renderer->device->GetDeviceRemovedReason()))
   {
      // No completion proof on a live device. Keep the outstanding command storage alive until process exit.
      Log::Error("Display: retaining the composition renderer after an incomplete submission");
      return;
   }
   if (renderer->device)
   {
      Resources::Allocator::D3D12::Release(renderer->device.Get(), renderer->copy_key);
      Resources::Allocator::D3D12::Release(renderer->device.Get(), renderer->hudless_key);
   }
   if (renderer->event)
      CloseHandle(renderer->event);
   delete renderer;
}

RendererPtr CreateRenderer(ID3D12CommandQueue* queue)
{
   RendererPtr renderer(new Renderer{.queue = queue});
   Renderer& r = *renderer;
   const uint64_t salt = uint64_t(reinterpret_cast<uintptr_t>(renderer.get())) * 0x9E3779B97F4A7C15ull;
   r.copy_key = "display_composition_source"_h ^ salt;
   r.hudless_key = "display_composed_hudless"_h ^ salt;
   if (FAILED(queue->GetDevice(IID_PPV_ARGS(&r.device))))
      return nullptr;
   const D3D12_DESCRIPTOR_HEAP_DESC views_desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, .NumDescriptors = VIEWS * FRAMES, .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
   const D3D12_DESCRIPTOR_HEAP_DESC targets_desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = FRAMES};
   const D3D12_HEAP_PROPERTIES upload_heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
   const D3D12_RESOURCE_DESC upload_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
      .Width = CBUFFER_SLICE * FRAMES,
      .Height = 1,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .SampleDesc = {1, 0},
      .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   if (FAILED(r.device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&r.views))) || FAILED(r.device->CreateDescriptorHeap(&targets_desc, IID_PPV_ARGS(&r.targets))) ||
      FAILED(r.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r.upload))) ||
      FAILED(r.upload->Map(0, nullptr, reinterpret_cast<void**>(&r.upload_data))))
      return nullptr;
   for (FrameSlot& frame : r.frames)
   {
      if (FAILED(r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator))))
         return nullptr;
   }
   if (FAILED(r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.frames[0].allocator.Get(), nullptr, IID_PPV_ARGS(&r.command_list))) || FAILED(r.command_list->Close()) ||
      FAILED(r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r.fence))))
      return nullptr;
   r.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   r.view_increment = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
   r.target_increment = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   for (uint32_t i = 0; i < FRAMES; i++)
      WriteNullViews(r, {r.views->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * VIEWS * r.view_increment});
   r.views->SetName(L"Luma display composition views");
   r.command_list->SetName(L"Luma display composition");
   return renderer;
}

bool WaitIdle(Renderer& renderer)
{
   return Wait(renderer, renderer.fence_value);
}

uint64_t GetHudlessKey(const Renderer& renderer)
{
   return renderer.hudless_key;
}

bool Compose(Renderer& renderer, ID3D12Resource* source, ID3D12Resource* target, const Pass& pass, D3D12_RESOURCE_STATES source_state, uint64_t target_key)
{
   const D3D12_RESOURCE_DESC target_desc = target->GetDesc();
   const Pipeline* pipeline = GetPipeline(renderer, target_desc.Format);
   if (!pipeline)
      return false;
   const bool in_place = source == target;

   const uint32_t index = renderer.frame++ % FRAMES;
   FrameSlot& frame = renderer.frames[index];
   if (!Wait(renderer, frame.fence_value) || FAILED(frame.allocator->Reset()))
      return false;
   ID3D12GraphicsCommandList* command_list = renderer.command_list.Get();
   if (FAILED(command_list->Reset(frame.allocator.Get(), nullptr)))
      return false;
   // Luma's own list: its Reset isn't the hooks'. What it referenced before is the queue's to release.
   Hooks::Lifetime::D3D12::ForgetReferences(command_list);
#if DEVELOPMENT
   Trace::Capture::D3D12::RecordReset(command_list);
#endif
   if (target_key)
      Resources::Allocator::D3D12::Reference(command_list, renderer.device.Get(), target_key);
   if (in_place && !(source = GetCopy(renderer, command_list, target_desc)))
   {
      command_list->Close();
      return false;
   }

   const D3D12_CPU_DESCRIPTOR_HANDLE views = {renderer.views->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * VIEWS * renderer.view_increment};
   WriteNullViews(renderer, views);
   const D3D12_RESOURCE_DESC source_desc = source->GetDesc();
   const D3D12_SHADER_RESOURCE_VIEW_DESC view_desc = {.Format = source_desc.Format,
      .ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D,
      .Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
      .Texture2D = {.MipLevels = 1}};
   renderer.device->CreateShaderResourceView(source, &view_desc, views);
   Resources::Database::CustomData custom = pass.custom;
#if DEVELOPMENT
   Trace::DebugDraw::BindD3D12(renderer.device.Get(), views, renderer.view_increment, custom.custom_data_2, custom.custom_data_3);
#endif
   const D3D12_CPU_DESCRIPTOR_HANDLE target_view = {renderer.targets->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * renderer.target_increment};
   const D3D12_RENDER_TARGET_VIEW_DESC target_view_desc = {.Format = target_desc.Format, .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D};
   renderer.device->CreateRenderTargetView(target, &target_view_desc, target_view);

   SetCurrent(pass);
   const Resources::Database::WriteTarget write_target = {renderer.device.Get(), Devices::Find(renderer.device.Get())};
   std::byte* slice = renderer.upload_data + size_t(index) * CBUFFER_SLICE;
   const D3D12_GPU_VIRTUAL_ADDRESS slice_address = renderer.upload->GetGPUVirtualAddress() + uint64_t(index) * CBUFFER_SLICE;
   std::vector<D3D12_GPU_VIRTUAL_ADDRESS> addresses;
   uint32_t offset = 0;
   for (const uint32_t entry_index : pipeline->cbuffers)
   {
      const Resources::Database::Entry& entry = Resources::Database::Get(entry_index);
      const uint32_t size = (entry.size + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1) & ~(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1);
      if (offset + size > CBUFFER_SLICE)
         break;
      std::memset(slice + offset, 0, size);
      entry.write(std::span(slice + offset, entry.size), custom, write_target);
      addresses.push_back(slice_address + offset);
      offset += size;
   }

   std::vector<D3D12_RESOURCE_BARRIER> barriers;
   if (in_place)
   {
      barriers = {Transition(target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE), Transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
      command_list->ResourceBarrier(UINT(barriers.size()), barriers.data());
      command_list->CopyResource(source, target);
      barriers = {Transition(target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
         Transition(source, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)};
   }
   else
   {
      barriers = {Transition(target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET)};
      // A source already readable by pixel shaders stays where it is
      if ((source_state & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0)
         barriers.push_back(Transition(source, source_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
   }
   command_list->ResourceBarrier(UINT(barriers.size()), barriers.data());

   ID3D12DescriptorHeap* heaps[] = {renderer.views.Get()};
   command_list->SetDescriptorHeaps(1, heaps);
   command_list->SetGraphicsRootSignature(pipeline->signature.Get());
   command_list->SetPipelineState(pipeline->state.Get());
   command_list->SetGraphicsRootDescriptorTable(0, {renderer.views->GetGPUDescriptorHandleForHeapStart().ptr + uint64_t(index) * VIEWS * renderer.view_increment});
   for (uint32_t i = 0; i < addresses.size(); i++)
      command_list->SetGraphicsRootConstantBufferView(i + 1, addresses[i]);
   command_list->OMSetRenderTargets(1, &target_view, FALSE, nullptr);
   const D3D12_VIEWPORT viewport = {0.f, 0.f, float(target_desc.Width), float(target_desc.Height), 0.f, 1.f};
   const D3D12_RECT scissor = {0, 0, LONG(target_desc.Width), LONG(target_desc.Height)};
   command_list->RSSetViewports(1, &viewport);
   command_list->RSSetScissorRects(1, &scissor);
   command_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   command_list->DrawInstanced(4, 1, 0, 0);
#if DEVELOPMENT
   Trace::Capture::RecordLumaPass(command_list, Resources::Database::GetName(PIXEL_SHADER));
#endif

   for (D3D12_RESOURCE_BARRIER& barrier : barriers)
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
   if (barriers.size() > 1)
      barriers[1].Transition.StateAfter = in_place ? D3D12_RESOURCE_STATE_COMMON : source_state;
   command_list->ResourceBarrier(UINT(barriers.size()), barriers.data());
   if (FAILED(command_list->Close()))
      return false;

   frame.pipeline = pipeline->state;
   frame.signature = pipeline->signature;
   ID3D12CommandList* command_lists[] = {command_list};
   renderer.queue->ExecuteCommandLists(1, command_lists);
   if (FAILED(renderer.queue->Signal(renderer.fence.Get(), renderer.fence_value + 1)))
   {
      renderer.submission_failed = true;
      return false;
   }
   frame.fence_value = ++renderer.fence_value;
   return true;
}
} // namespace D3D12
} // namespace Composition
} // namespace Display
} // namespace Luma
