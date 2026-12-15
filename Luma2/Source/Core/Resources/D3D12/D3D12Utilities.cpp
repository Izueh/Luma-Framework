#include "Resources/D3D12/D3D12Utilities.hpp"

#include "Draw/D3D12/D3D12Draw.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include <mutex>
#include <unordered_map>

namespace Luma::Resources::Utilities::D3D12 {
namespace {
using Microsoft::WRL::ComPtr;
namespace Lifetime = Hooks::Lifetime::D3D12;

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
   const D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1}};
   D3D12_ROOT_PARAMETER param = {};
   param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   param.DescriptorTable = {2, ranges};
   D3D12_STATIC_SAMPLER_DESC sampler = {};
   sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
   sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   sampler.MaxAnisotropy = 1;
   sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
   D3D12_ROOT_SIGNATURE_DESC desc = {1, &param, 1, &sampler};
   ComPtr<ID3DBlob> blob;
   return serialize && SUCCEEDED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) &&
      SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&state.root)));
}

bool Dispatch(ID3D12GraphicsCommandList* list, uint64_t hash, ID3D12Resource* source, ID3D12Resource* target)
{
   if (!Bindings::GetOptions().track_compute || !Settings::IsEnabled() || !list || !target || source == target) return false;
   if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && list->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) return false;
   const bool lut = hash == "Luma_NormalizeLUT3D"_h;
   const bool mips = hash == "Luma_GenerateSanitizedMip_CS"_h;
   const auto desc = target->GetDesc();
   if (desc.Dimension != (lut ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D) || desc.SampleDesc.Count != 1 ||
      !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || (lut ? (desc.Width < 2 || desc.Height < 2 || desc.DepthOrArraySize < 2) : desc.DepthOrArraySize != 1)) return false;
   if (source)
   {
      const auto input = source->GetDesc();
      if (input.Dimension != desc.Dimension || input.Width != desc.Width || input.Height != desc.Height || input.DepthOrArraySize != desc.DepthOrArraySize ||
         input.SampleDesc.Count != 1 || (input.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
   }
   const UINT passes = mips ? desc.MipLevels - 1 : 1;
   if (!passes) return true;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D12Device> device;
   if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return false;
   D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {desc.Format};
   if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
      !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) || (!source && !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD))) return false;
   if (source)
   {
      support = {source->GetDesc().Format};
      if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
         !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) || (lut && !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))) return false;
   }
   const auto store = Shaders::GetStore(device.Get());
   const auto index = Database::Find(hash);
   if (!store || !index) return false;
   const auto shader = Database::GetShader(*store, *index).compiled;
   if (!shader || shader->bytecode.empty()) return false;
   auto* state = Hooks::Lifetime::GetOrCreateStateCached<DeviceState>(device.Get());
   if (!state) return false;
   std::scoped_lock lock(state->mutex);
   if (!state->root && !CreateRoot(device.Get(), *state)) return false;
   auto& pipeline = state->pipelines[hash];
   if (pipeline.shader != shader)
   {
      D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
      pso.pRootSignature = state->root.Get();
      pso.CS = {shader->bytecode.data(), shader->bytecode.size()};
      ComPtr<ID3D12PipelineState> object;
      if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&object)))) return false;
      pipeline = {shader, object};
   }

   // Descriptors must remain immutable until execution. Keep a complete table per dispatch.
   constexpr UINT STRIDE = 3;
   D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, STRIDE * passes, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
   ComPtr<ID3D12DescriptorHeap> heap;
   if (FAILED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap))) || !Retain(list, heap.Get()) ||
      !Retain(list, state->root.Get()) || !Retain(list, pipeline.object.Get())) return false;
   const UINT step = device->GetDescriptorHandleIncrementSize(heap_desc.Type);
   auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
   auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
   D3D12_RESOURCE_BARRIER barrier = {};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
   barrier.UAV.pResource = target;
   list->SetDescriptorHeaps(1, heap.GetAddressOf());
   list->SetComputeRootSignature(state->root.Get());
   list->SetPipelineState(pipeline.object.Get());
   list->ResourceBarrier(1, &barrier);
   for (UINT i = 0; i < passes; ++i)
   {
      D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
      srv.Format = DXGI_FORMAT_R32_FLOAT;
      srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv.Texture2D.MipLevels = 1;
      device->CreateShaderResourceView(source, source ? nullptr : &srv, cpu);
      cpu.ptr += step;
      for (UINT slot = 0; slot < 2; ++slot)
      {
         D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
         const bool active = mips || !slot;
         uav.Format = active ? desc.Format : DXGI_FORMAT_R32_FLOAT;
         uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
         uav.Texture2D.MipSlice = active ? i + slot : 0;
         if (lut && active)
         {
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            uav.Texture3D = {0, 0, desc.DepthOrArraySize};
         }
         device->CreateUnorderedAccessView(active ? target : nullptr, nullptr, &uav, cpu);
         cpu.ptr += step;
      }
      list->SetComputeRootDescriptorTable(0, gpu);
      const UINT mip = mips ? i + 1 : 0;
      list->Dispatch((std::max(1u, UINT(desc.Width) >> mip) + 7) / 8, (std::max(1u, desc.Height >> mip) + 7) / 8, (desc.DepthOrArraySize + 7) / 8);
      list->ResourceBarrier(1, &barrier);
      gpu.ptr += UINT64(STRIDE) * step;
   }
   list->SetComputeRootSignature(nullptr);
   Database::D3D12::RestoreListState(list);
   Shaders::Variants::D3D12::RestorePipeline(list);
   return true;
}
} // namespace

void ReleaseDeviceObjects(ID3D12Device* device) { Hooks::Lifetime::RemoveState<DeviceState>(device); }

bool Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target, D3D12_RESOURCE_STATES source_state, D3D12_RESOURCE_STATES target_state)
{
   return Draw::D3D12::Copy(list, target, source, {.destination_state = target_state, .source_state = source_state});
}

bool SanitizeRGBA(ID3D12GraphicsCommandList* list, ID3D12Resource* texture) { return Dispatch(list, "Luma_SanitizeRGBA_CS"_h, nullptr, texture); }

bool SanitizeAlpha(ID3D12GraphicsCommandList* list, ID3D12Resource* texture) { return Dispatch(list, "Luma_SanitizeAlpha"_h, nullptr, texture); }

bool GenerateSanitizedMips(ID3D12GraphicsCommandList* list, ID3D12Resource* texture) { return Dispatch(list, "Luma_GenerateSanitizedMip_CS"_h, nullptr, texture); }

bool KarisAverage(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target) { return source && Dispatch(list, "Luma_KarisAverage"_h, source, target); }

bool NormalizeLUT3D(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target) { return source && Dispatch(list, "Luma_NormalizeLUT3D"_h, source, target); }
} // namespace Luma::Resources::Utilities::D3D12
