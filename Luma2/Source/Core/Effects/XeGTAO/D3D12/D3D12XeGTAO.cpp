#include "Effects/XeGTAO/D3D12/D3D12XeGTAO.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/Trace.hpp"
#include <mutex>
#include <unordered_map>

namespace Luma::Effects::XeGTAO::D3D12 {
namespace {

using Microsoft::WRL::ComPtr;
namespace DB = Resources::Database;
namespace Lifetime = Hooks::Lifetime::D3D12;
constexpr auto READ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto WRITE = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto COPY = D3D12_RESOURCE_STATE_COPY_DEST;

struct Pipeline
{
   std::shared_ptr<const Shaders::CompiledShader> shader;
   ComPtr<ID3D12PipelineState> object;
};

struct DeviceState
{
   std::mutex mutex;
   ComPtr<ID3D12RootSignature> root;
   std::unordered_map<uint64_t, Pipeline> pipelines;
   ComPtr<ID3D12Resource> upload, lut, depth, ao[2];
   UINT width = 0, height = 0;
};

bool Retain(ID3D12GraphicsCommandList* list, IUnknown* object)
{
   Lifetime::RetainedObject ref;
   Lifetime::Replace(ref, ComPtr<IUnknown>(object));
   return Lifetime::Reference(list, ref) != nullptr;
}

bool CreateRoot(ID3D12Device* device, DeviceState& state)
{
   const auto module = GetModuleHandleW(L"d3d12.dll");
   const auto serialize = module ? reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(GetProcAddress(module, "D3D12SerializeRootSignature")) : nullptr;
   D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 5, 0, 0, 3}};
   D3D12_ROOT_PARAMETER params[2] = {};
   params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
   params[0].Constants = {0, 0, sizeof(Constants) / 4};
   params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   params[1].DescriptorTable = {2, ranges};
   D3D12_STATIC_SAMPLER_DESC sampler = {};
   sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
   sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   sampler.MaxAnisotropy = 1;
   sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
   sampler.MaxLOD = D3D12_FLOAT32_MAX;
   D3D12_ROOT_SIGNATURE_DESC desc = {2, params, 1, &sampler};
   ComPtr<ID3DBlob> blob;
   return serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) && SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&state.root)));
}

bool CreateTexture(ID3D12Device* device, ComPtr<ID3D12Resource>& result, UINT width, UINT height, DXGI_FORMAT format, UINT16 mips = 1)
{
   const bool lut = format == DXGI_FORMAT_R16_UINT;
   const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
   D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, mips, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, lut ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
   return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, lut ? COPY : READ, nullptr, IID_PPV_ARGS(&result)));
}

bool CreateLut(ID3D12Device* device, DeviceState& state)
{
   if (!CreateTexture(device, state.lut, 64, 64, DXGI_FORMAT_R16_UINT)) return false;
   const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD};
   D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 64 * 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   ComPtr<ID3D12Resource> upload;
   if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) return false;
   void* mapped = nullptr;
   const D3D12_RANGE empty = {};
   if (FAILED(upload->Map(0, &empty, &mapped))) return false;
   const auto data = HilbertLut();
   for (UINT i = 0; i < 64; ++i)
      std::memcpy(static_cast<char*>(mapped) + 256 * i, data.data() + 64 * i, 128);
   upload->Unmap(0, nullptr);
   state.upload = std::move(upload);
   return true;
}

bool Prepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, DeviceState& state, const Params& p, bool normals, ID3D12PipelineState** psos)
{
   if (!state.root && !CreateRoot(device, state)) return false;
   if (!state.upload && !CreateLut(device, state)) return false;
   if (state.width != p.width || state.height != p.height)
   {
      state.width = 0;
      if (!CreateTexture(device, state.depth, p.width, p.height, DXGI_FORMAT_R32_FLOAT, 5)) return false;
      for (auto& ao : state.ao)
         if (!CreateTexture(device, ao, p.width, p.height, DXGI_FORMAT_R8G8_UNORM)) return false;
      state.width = p.width;
      state.height = p.height;
   }
   IUnknown* objects[] = {state.depth.Get(), state.ao[0].Get(), state.ao[1].Get(), state.lut.Get(), state.upload.Get(), state.root.Get()};
   for (auto* object : objects)
      if (!Retain(list, object)) return false;
   const auto store = Shaders::GetStore(device);
   if (!store) return false;
   auto hashes = ShadersFor(p, normals);
   for (unsigned i = 0; i < Count; ++i)
   {
      if (!hashes[i]) continue;
      auto index = DB::Find(hashes[i]);
      if (!index) return false;
      auto shader = DB::GetShader(*store, *index).compiled;
      if (!shader || shader->bytecode.empty()) return false;
      auto& cached = state.pipelines[hashes[i]];
      if (cached.shader != shader)
      {
         D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
         desc.pRootSignature = state.root.Get();
         desc.CS = {shader->bytecode.data(), shader->bytecode.size()};
         ComPtr<ID3D12PipelineState> pipeline;
         if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)))) return false;
         DB::D3D12::NamePipeline(pipeline.Get(), hashes[i]);
         cached = {shader, pipeline};
      }
      psos[i] = cached.object.Get();
      if (!Retain(list, psos[i])) return false;
   }
   return true;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   D3D12_RESOURCE_BARRIER barrier = {};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
   list->ResourceBarrier(1, &barrier);
}
} // namespace

void ReleaseDeviceObjects(ID3D12Device* device)
{
   if (IsEnabled()) Hooks::Lifetime::RemoveState<DeviceState>(device);
}

bool Draw(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, ID3D12Resource* output, const Params& p, ID3D12Resource* normals, DXGI_FORMAT depth_format)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !list || !depth || !output || depth == output || normals == output || !Valid(p)) return false;
   if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) return false;
   for (auto* texture : {depth, output, normals})
   {
      if (!texture) continue;
      auto desc = texture->GetDesc();
      if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != p.width || desc.Height != p.height || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1) return false;
      if (texture == output ? !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : bool(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
   }
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12Device> device;
   if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
   auto* state = Hooks::Lifetime::GetOrCreateStateCached<DeviceState>(device.Get());
   if (!state) return false;
   std::scoped_lock lock(state->mutex);
   ID3D12PipelineState* psos[Count] = {};
   if (!Prepare(device.Get(), list, *state, p, normals != nullptr, psos)) return false;

   // Descriptor contents must not change until execution. Two intermediate tables cover any number of alternating passes.
   constexpr UINT STRIDE = 8;
   const D3D12_DESCRIPTOR_HEAP_DESC desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5 * STRIDE, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
   ComPtr<ID3D12DescriptorHeap> heap;
   if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap))) || !Retain(list, heap.Get())) return false;
   const UINT increment = device->GetDescriptorHandleIncrementSize(desc.Type);
   const auto table = [&](UINT slot, ID3D12Resource* source, ID3D12Resource* dest) {
      auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
      cpu.ptr += SIZE_T(slot) * STRIDE * increment;
      ID3D12Resource* inputs[] = {source, slot == 1 ? normals : nullptr, slot == 1 ? state->lut.Get() : nullptr};
      for (auto* resource : inputs)
      {
         D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
         srv.Format = resource ? resource->GetDesc().Format : DXGI_FORMAT_R32_FLOAT;
         if (resource == depth && depth_format != DXGI_FORMAT_UNKNOWN) srv.Format = depth_format;
         srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
         srv.Texture2D.MipLevels = resource == state->depth.Get() ? 5 : 1;
         device->CreateShaderResourceView(resource, &srv, cpu);
         cpu.ptr += increment;
      }
      for (UINT mip = 0; mip < 5; ++mip)
      {
         auto* resource = slot == 0 || mip == 0 ? dest : nullptr;
         D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
         uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
         uav.Format = resource ? resource->GetDesc().Format : DXGI_FORMAT_R32_FLOAT;
         uav.Texture2D.MipSlice = resource ? mip : 0;
         device->CreateUnorderedAccessView(resource, nullptr, &uav, cpu);
         cpu.ptr += increment;
      }
   };
   auto& ao = state->ao;
   table(0, depth, state->depth.Get());
   table(1, state->depth.Get(), ao[0].Get());
   if (p.denoise_passes > 1) table(2, ao[0].Get(), ao[1].Get());
   if (p.denoise_passes > 2) table(3, ao[1].Get(), ao[0].Get());
   table(4, ao[p.denoise_passes ? ((p.denoise_passes - 1) & 1) : 0].Get(), output);

   // Repeat the small LUT copy so lists can execute in any order, including after a discarded first recording.
   D3D12_TEXTURE_COPY_LOCATION dst = {state->lut.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
   D3D12_TEXTURE_COPY_LOCATION src = {state->upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
   src.PlacedFootprint = {0, {DXGI_FORMAT_R16_UINT, 64, 64, 1, 256}};
   list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
   Transition(list, state->lut.Get(), COPY, READ);
   const auto constants = Parameters(p);
   list->SetDescriptorHeaps(1, heap.GetAddressOf());
   list->SetComputeRootSignature(state->root.Get());
   list->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &constants, 0);
   const auto hashes = ShadersFor(p, normals != nullptr);
   const auto dispatch = [&](Pass pass, UINT slot, ID3D12Resource* dest, UINT x, UINT y) {
      if (dest != output) Transition(list, dest, READ, WRITE);
      auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
      gpu.ptr += UINT64(slot) * STRIDE * increment;
      list->SetComputeRootDescriptorTable(1, gpu);
      list->SetPipelineState(psos[pass]);
      list->Dispatch((p.width + x - 1) / x, (p.height + y - 1) / y, 1);
      Trace::Capture::RecordLumaPass(list, DB::GetName(hashes[pass]), ShaderStage::Compute);
      if (dest != output) Transition(list, dest, WRITE, READ);
   };
   dispatch(Prefilter, 0, state->depth.Get(), 16, 16);
   dispatch(Main, 1, ao[0].Get(), 8, 8);
   Transition(list, state->lut.Get(), READ, COPY);
   for (UINT i = 1; i < p.denoise_passes; ++i)
      dispatch(Denoise, 2 + ((i - 1) & 1), ao[i & 1].Get(), 16, 8);
   D3D12_RESOURCE_BARRIER barrier = {};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
   barrier.UAV.pResource = output;
   list->ResourceBarrier(1, &barrier);
   dispatch(Final, 4, output, p.denoise_passes ? 16 : 8, 8);
   list->ResourceBarrier(1, &barrier);
   // A graphics-only caller may have no compute root signature to replay.
   list->SetComputeRootSignature(nullptr);
   DB::D3D12::RestoreListState(list);
   Shaders::Variants::D3D12::RestorePipeline(list);
   return true;
}
} // namespace Luma::Effects::XeGTAO::D3D12
