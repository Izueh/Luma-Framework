#include "Hooks/HookManager.hpp"

#include <functional>
#include <initializer_list>
#include <span>
#include <vector>

#include <d3d12.h>
#include <intrin.h>

#include "Game/Game.hpp"
#include "Handlers/D3D12/D3D12Handlers.hpp"
#if DEVELOPMENT
#include "Trace/D3D12/D3D12Capture.hpp"
#endif
#include "Hooks/Detours.hpp"
#include "Hooks/VtableSlots.h"

namespace Luma {
namespace Hooks {
namespace {

using Detours::original;
using Game::D3D12::DrawFunction;

// ---- Command list lifecycle and pipeline binds ----

HRESULT STDMETHODCALLTYPE Reset(ID3D12GraphicsCommandList* command_list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pipeline)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreReset, command_list, std::ref(pipeline));
   return original<&Reset>(command_list, allocator, pipeline);
}

void STDMETHODCALLTYPE ClearState(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState* pipeline)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreClearState, command_list, std::ref(pipeline));
   original<&ClearState>(command_list, pipeline);
}

void STDMETHODCALLTYPE SetPipelineState(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState* pipeline)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetPipelineState, command_list, std::ref(pipeline));
   original<&SetPipelineState>(command_list, pipeline);
}

void STDMETHODCALLTYPE SetPipelineState1(ID3D12GraphicsCommandList4* command_list, ID3D12StateObject* state_object)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetStateObject, static_cast<ID3D12GraphicsCommandList*>(command_list));
   original<&SetPipelineState1>(command_list, state_object);
}

void STDMETHODCALLTYPE SetGraphicsRootSignature(ID3D12GraphicsCommandList* command_list, ID3D12RootSignature* root_signature)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetRootSignature, command_list, false, root_signature);
   original<&SetGraphicsRootSignature>(command_list, root_signature);
}

void STDMETHODCALLTYPE SetComputeRootSignature(ID3D12GraphicsCommandList* command_list, ID3D12RootSignature* root_signature)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetRootSignature, command_list, true, root_signature);
   original<&SetComputeRootSignature>(command_list, root_signature);
}

void STDMETHODCALLTYPE SetDescriptorHeaps(ID3D12GraphicsCommandList* command_list, UINT count, ID3D12DescriptorHeap* const* heaps)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetDescriptorHeaps, command_list, count, heaps);
   original<&SetDescriptorHeaps>(command_list, count, heaps);
}

// The root arguments, graphics and compute: one detour per function, the same handlers
template <bool Compute>
void STDMETHODCALLTYPE SetRootDescriptorTable(ID3D12GraphicsCommandList* command_list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetRootTable, command_list, Compute, index, table);
   original<&SetRootDescriptorTable<Compute>>(command_list, index, table);
}

template <bool Compute>
void STDMETHODCALLTYPE SetRoot32BitConstant(ID3D12GraphicsCommandList* command_list, UINT index, UINT value, UINT offset)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetRootConstants, command_list, Compute, index, 1u, static_cast<const void*>(&value), offset);
   original<&SetRoot32BitConstant<Compute>>(command_list, index, value, offset);
}

template <bool Compute>
void STDMETHODCALLTYPE SetRoot32BitConstants(ID3D12GraphicsCommandList* command_list, UINT index, UINT count, const void* values, UINT offset)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetRootConstants, command_list, Compute, index, count, values, offset);
   original<&SetRoot32BitConstants<Compute>>(command_list, index, count, values, offset);
}

// Root CBVs, SRVs and UAVs: the address alone (the parameter's type says which)
template <bool Compute, Handlers::RootDescriptorKind Kind>
void STDMETHODCALLTYPE SetRootDescriptor(ID3D12GraphicsCommandList* command_list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetRootDescriptor, command_list, Compute, index, address, Kind);
   original<&SetRootDescriptor<Compute, Kind>>(command_list, index, address);
}

// ---- Render targets and rasterizer/OM state ----

void STDMETHODCALLTYPE OMSetRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreOMSetRenderTargets, command_list, count, std::ref(render_targets), std::ref(single_range), std::ref(depth_stencil));
   original<&OMSetRenderTargets>(command_list, count, render_targets, single_range, depth_stencil);
}

void STDMETHODCALLTYPE RSSetViewports(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_VIEWPORT* viewports)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetViewports, command_list, std::ref(count), std::ref(viewports));
   original<&RSSetViewports>(command_list, count, viewports);
}

void STDMETHODCALLTYPE RSSetScissorRects(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RECT* rects)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetScissorRects, command_list, std::ref(count), std::ref(rects));
   original<&RSSetScissorRects>(command_list, count, rects);
}

void STDMETHODCALLTYPE IASetPrimitiveTopology(ID3D12GraphicsCommandList* command_list, D3D12_PRIMITIVE_TOPOLOGY topology)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetTopology, command_list, topology);
   original<&IASetPrimitiveTopology>(command_list, topology);
}

void STDMETHODCALLTYPE OMSetBlendFactor(ID3D12GraphicsCommandList* command_list, const FLOAT factor[4])
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetBlendFactor, command_list, factor);
   original<&OMSetBlendFactor>(command_list, factor);
}

void STDMETHODCALLTYPE OMSetStencilRef(ID3D12GraphicsCommandList* command_list, UINT stencil_ref)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreSetStencilRef, command_list, stencil_ref);
   original<&OMSetStencilRef>(command_list, stencil_ref);
}

// ---- Barriers, copies and clears ----

// Handlers may change resources/handles for mirrors or skip the call.
void STDMETHODCALLTYPE ResourceBarrier(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
   std::span<const D3D12_RESOURCE_BARRIER> final_barriers(barriers, barriers ? count : 0);
   if (Detours::IsGameCall(_ReturnAddress()))
      final_barriers = Detours::Report(&Handlers::PreResourceBarrier, command_list, final_barriers);
   original<&ResourceBarrier>(command_list, UINT(final_barriers.size()), final_barriers.empty() ? barriers : final_barriers.data());
}

void STDMETHODCALLTYPE CopyResource(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, ID3D12Resource* source)
{
   if (Detours::IsGameCall(_ReturnAddress()) && Detours::Report(&Handlers::PreCopyResource, command_list, std::ref(destination), std::ref(source)))
      return;
   original<&CopyResource>(command_list, destination, source);
}

void STDMETHODCALLTYPE CopyTextureRegion(ID3D12GraphicsCommandList* command_list, const D3D12_TEXTURE_COPY_LOCATION* destination, UINT x, UINT y, UINT z,
   const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* box)
{
   if (!Detours::IsGameCall(_ReturnAddress()) || !destination || !source)
      return original<&CopyTextureRegion>(command_list, destination, x, y, z, source, box);
   D3D12_TEXTURE_COPY_LOCATION destination_copy = *destination;
   D3D12_TEXTURE_COPY_LOCATION source_copy = *source;
   if (Detours::Report(&Handlers::PreCopyTextureRegion, command_list, std::ref(destination_copy), std::ref(x), std::ref(y), std::ref(z), std::ref(source_copy), std::ref(box)))
      return;
   original<&CopyTextureRegion>(command_list, &destination_copy, x, y, z, &source_copy, box);
}

void STDMETHODCALLTYPE CopyBufferRegion(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, UINT64 destination_offset, ID3D12Resource* source,
   UINT64 source_offset, UINT64 size)
{
   if (Detours::IsGameCall(_ReturnAddress()) && Detours::Report(&Handlers::PreCopyBufferRegion, command_list, destination, destination_offset, source, source_offset, size))
      return;
   original<&CopyBufferRegion>(command_list, destination, destination_offset, source, source_offset, size);
}

void STDMETHODCALLTYPE ResolveSubresource(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, UINT destination_subresource, ID3D12Resource* source,
   UINT source_subresource, DXGI_FORMAT format)
{
   if (Detours::IsGameCall(_ReturnAddress()) &&
      Detours::Report(&Handlers::PreResolveSubresource, command_list, std::ref(destination), destination_subresource, std::ref(source), source_subresource, std::ref(format)))
      return;
   original<&ResolveSubresource>(command_list, destination, destination_subresource, source, source_subresource, format);
}

void STDMETHODCALLTYPE ClearRenderTargetView(ID3D12GraphicsCommandList* command_list, D3D12_CPU_DESCRIPTOR_HANDLE view, const FLOAT color[4], UINT rect_count,
   const D3D12_RECT* rects)
{
   if (Detours::IsGameCall(_ReturnAddress()) && Detours::Report(&Handlers::PreClearRenderTargetView, command_list, std::ref(view), color, rect_count, std::ref(rects)))
      return;
   original<&ClearRenderTargetView>(command_list, view, color, rect_count, rects);
}

template <size_t Index>
void STDMETHODCALLTYPE ClearDepthStencilView(ID3D12GraphicsCommandList* command_list, D3D12_CPU_DESCRIPTOR_HANDLE view, D3D12_CLEAR_FLAGS flags, FLOAT depth,
   UINT8 stencil, UINT rect_count, const D3D12_RECT* rects)
{
   if (Detours::IsGameCall(_ReturnAddress()) &&
      Detours::Report(&Handlers::PreClearDepthStencilView, command_list, std::ref(view), flags, depth, stencil, rect_count, std::ref(rects)))
      return;
   original<&ClearDepthStencilView<Index>>(command_list, view, flags, depth, stencil, rect_count, rects);
}

template <size_t Index>
void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(ID3D12GraphicsCommandList* command_list, D3D12_GPU_DESCRIPTOR_HANDLE gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
   ID3D12Resource* resource, const UINT values[4], UINT rect_count, const D3D12_RECT* rects)
{
   if (Detours::IsGameCall(_ReturnAddress()) &&
      Detours::Report(&Handlers::PreClearUnorderedAccessView, command_list, std::ref(gpu), std::ref(cpu), std::ref(resource), Handlers::ClearValues{values, nullptr}, rect_count,
         rects))
      return;
   original<&ClearUnorderedAccessViewUint<Index>>(command_list, gpu, cpu, resource, values, rect_count, rects);
}

template <size_t Index>
void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(ID3D12GraphicsCommandList* command_list, D3D12_GPU_DESCRIPTOR_HANDLE gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
   ID3D12Resource* resource, const FLOAT values[4], UINT rect_count, const D3D12_RECT* rects)
{
   if (Detours::IsGameCall(_ReturnAddress()) &&
      Detours::Report(&Handlers::PreClearUnorderedAccessView, command_list, std::ref(gpu), std::ref(cpu), std::ref(resource), Handlers::ClearValues{nullptr, values}, rect_count,
         rects))
      return;
   original<&ClearUnorderedAccessViewFloat<Index>>(command_list, gpu, cpu, resource, values, rect_count, rects);
}

// ---- Draws, dispatches and bundles ----

// The handler may skip the game's call.
template <size_t Index>
void STDMETHODCALLTYPE DrawInstanced(ID3D12GraphicsCommandList* command_list, UINT vertex_count, UINT instance_count, UINT start_vertex, UINT start_instance)
{
   const bool game_call = Detours::IsGameCall(_ReturnAddress());
   const auto draw = Game::D3D12::DrawCall{.function = DrawFunction::DrawInstanced, .vertex_or_index_count = vertex_count, .instance_count = instance_count, .start_vertex_or_index = start_vertex, .start_instance = start_instance};
   const bool handled = game_call &&
      Detours::Report(&Handlers::PreDraw, command_list,
         draw);
   if (!handled)
      original<&DrawInstanced<Index>>(command_list, vertex_count, instance_count, start_vertex, start_instance);
   if (game_call)
      Detours::Report(&Handlers::PostDraw, command_list);
}

template <size_t Index>
void STDMETHODCALLTYPE DrawIndexedInstanced(ID3D12GraphicsCommandList* command_list, UINT index_count, UINT instance_count, UINT start_index, INT base_vertex,
   UINT start_instance)
{
   const bool game_call = Detours::IsGameCall(_ReturnAddress());
   const auto draw = Game::D3D12::DrawCall{.function = DrawFunction::DrawIndexedInstanced, .vertex_or_index_count = index_count, .instance_count = instance_count, .start_vertex_or_index = start_index, .base_vertex = base_vertex, .start_instance = start_instance};
   const bool handled = game_call &&
      Detours::Report(&Handlers::PreDraw, command_list,
         draw);
   if (!handled)
      original<&DrawIndexedInstanced<Index>>(command_list, index_count, instance_count, start_index, base_vertex, start_instance);
   if (game_call)
      Detours::Report(&Handlers::PostDraw, command_list);
}

template <size_t Index>
void STDMETHODCALLTYPE DispatchMesh(ID3D12GraphicsCommandList6* command_list, UINT x, UINT y, UINT z)
{
   const bool game_call = Detours::IsGameCall(_ReturnAddress());
   const auto draw = Game::D3D12::DrawCall{.function = DrawFunction::DispatchMesh, .mesh_groups = {x, y, z}};
   const bool handled = game_call &&
      Detours::Report(&Handlers::PreDraw, static_cast<ID3D12GraphicsCommandList*>(command_list), draw);
   if (!handled)
      original<&DispatchMesh<Index>>(command_list, x, y, z);
   if (game_call)
      Detours::Report(&Handlers::PostDraw, static_cast<ID3D12GraphicsCommandList*>(command_list));
}

template <size_t Index>
void STDMETHODCALLTYPE Dispatch(ID3D12GraphicsCommandList* command_list, UINT x, UINT y, UINT z)
{
   const bool game_call = Detours::IsGameCall(_ReturnAddress());
   const bool handled = game_call && Detours::Report(&Handlers::PreDispatch, command_list, Game::D3D12::DispatchCall{.x = x, .y = y, .z = z});
   if (!handled)
      original<&Dispatch<Index>>(command_list, x, y, z);
   if (game_call)
      Detours::Report(&Handlers::PostDispatch, command_list);
}

void STDMETHODCALLTYPE ExecuteIndirect(ID3D12GraphicsCommandList* command_list, ID3D12CommandSignature* signature, UINT max_count, ID3D12Resource* arguments,
   UINT64 arguments_offset, ID3D12Resource* count_buffer, UINT64 count_offset)
{
   const bool game_call = Detours::IsGameCall(_ReturnAddress());
   const Game::D3D12::IndirectArguments indirect{signature, max_count, arguments, arguments_offset, count_buffer, count_offset};
   const bool handled = game_call &&
      Detours::Report(&Handlers::PreExecuteIndirect, command_list, indirect);
   if (!handled)
      original<&ExecuteIndirect>(command_list, signature, max_count, arguments, arguments_offset, count_buffer, count_offset);
   if (game_call)
      Detours::Report(&Handlers::PostExecuteIndirect, command_list);
}

void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList* command_list, ID3D12GraphicsCommandList* bundle)
{
   if (Detours::IsGameCall(_ReturnAddress()))
      Detours::Report(&Handlers::PreExecuteBundle, command_list, bundle);
   original<&ExecuteBundle>(command_list, bundle);
}

template <auto Detour, Vtables::Interface Vtable = Vtables::Interface::D3D12GraphicsCommandList>
Hook ListHook(uint32_t slot, const char* name, const IID& version = GUID_NULL, bool interchangeable = false)
{
   return {VtableTarget{Vtable, slot, name, version}, reinterpret_cast<void*>(Detour), reinterpret_cast<void**>(&original<Detour>), interchangeable};
}
} // namespace

void InstallD3D12CommandList(const D3D12::Functions& functions)
{
   using D3D12::Function;
   std::vector<Hook> hooks;
   const auto add = [&](Function function, std::initializer_list<Hook> function_hooks) {
      if (functions.test(size_t(function)))
         hooks.insert(hooks.end(), function_hooks);
   };
   add(Function::Reset, {ListHook<&Reset>(LumaSlot_ID3D12GraphicsCommandList_Reset, "ID3D12GraphicsCommandList::Reset")});
   add(Function::ClearState, {ListHook<&ClearState>(LumaSlot_ID3D12GraphicsCommandList_ClearState, "ID3D12GraphicsCommandList::ClearState")});
   add(Function::SetPipelineState, {
                                      ListHook<&SetPipelineState>(LumaSlot_ID3D12GraphicsCommandList_SetPipelineState, "ID3D12GraphicsCommandList::SetPipelineState"),
                                      ListHook<&SetPipelineState1>(LumaSlot_ID3D12GraphicsCommandList4_SetPipelineState1, "ID3D12GraphicsCommandList4::SetPipelineState1", __uuidof(ID3D12GraphicsCommandList4)),
                                   });
   add(Function::SetRootSignature, {
                                      ListHook<&SetGraphicsRootSignature>(LumaSlot_ID3D12GraphicsCommandList_SetGraphicsRootSignature, "ID3D12GraphicsCommandList::SetGraphicsRootSignature"),
                                      ListHook<&SetComputeRootSignature>(LumaSlot_ID3D12GraphicsCommandList_SetComputeRootSignature, "ID3D12GraphicsCommandList::SetComputeRootSignature"),
                                   });
   add(Function::SetDescriptorHeaps, {ListHook<&SetDescriptorHeaps>(LumaSlot_ID3D12GraphicsCommandList_SetDescriptorHeaps, "ID3D12GraphicsCommandList::SetDescriptorHeaps")});
   add(Function::SetRootArguments,
      {
         ListHook<&SetRootDescriptorTable<false>>(LumaSlot_ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable, "ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable"),
         ListHook<&SetRootDescriptorTable<true>>(LumaSlot_ID3D12GraphicsCommandList_SetComputeRootDescriptorTable, "ID3D12GraphicsCommandList::SetComputeRootDescriptorTable"),
         ListHook<&SetRoot32BitConstant<false>>(LumaSlot_ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstant, "ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant"),
         ListHook<&SetRoot32BitConstant<true>>(LumaSlot_ID3D12GraphicsCommandList_SetComputeRoot32BitConstant, "ID3D12GraphicsCommandList::SetComputeRoot32BitConstant"),
         ListHook<&SetRoot32BitConstants<false>>(LumaSlot_ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants, "ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants"),
         ListHook<&SetRoot32BitConstants<true>>(LumaSlot_ID3D12GraphicsCommandList_SetComputeRoot32BitConstants, "ID3D12GraphicsCommandList::SetComputeRoot32BitConstants"),
         ListHook<&SetRootDescriptor<false, Handlers::RootDescriptorKind::ConstantBuffer>>(LumaSlot_ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView, "ID3D12GraphicsCommandList::SetGraphicsRootConstantBufferView"),
         ListHook<&SetRootDescriptor<true, Handlers::RootDescriptorKind::ConstantBuffer>>(LumaSlot_ID3D12GraphicsCommandList_SetComputeRootConstantBufferView, "ID3D12GraphicsCommandList::SetComputeRootConstantBufferView"),
         ListHook<&SetRootDescriptor<false, Handlers::RootDescriptorKind::ShaderResource>>(LumaSlot_ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView, "ID3D12GraphicsCommandList::SetGraphicsRootShaderResourceView"),
         ListHook<&SetRootDescriptor<true, Handlers::RootDescriptorKind::ShaderResource>>(LumaSlot_ID3D12GraphicsCommandList_SetComputeRootShaderResourceView, "ID3D12GraphicsCommandList::SetComputeRootShaderResourceView"),
         ListHook<&SetRootDescriptor<false, Handlers::RootDescriptorKind::UnorderedAccess>>(LumaSlot_ID3D12GraphicsCommandList_SetGraphicsRootUnorderedAccessView, "ID3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView"),
         ListHook<&SetRootDescriptor<true, Handlers::RootDescriptorKind::UnorderedAccess>>(LumaSlot_ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView, "ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView"),
      });

   add(Function::OMSetRenderTargets, {ListHook<&OMSetRenderTargets>(LumaSlot_ID3D12GraphicsCommandList_OMSetRenderTargets, "ID3D12GraphicsCommandList::OMSetRenderTargets")});
   add(Function::SetFixedState, {
                                   ListHook<&RSSetViewports>(LumaSlot_ID3D12GraphicsCommandList_RSSetViewports, "ID3D12GraphicsCommandList::RSSetViewports"),
                                   ListHook<&RSSetScissorRects>(LumaSlot_ID3D12GraphicsCommandList_RSSetScissorRects, "ID3D12GraphicsCommandList::RSSetScissorRects"),
                                   ListHook<&IASetPrimitiveTopology>(LumaSlot_ID3D12GraphicsCommandList_IASetPrimitiveTopology, "ID3D12GraphicsCommandList::IASetPrimitiveTopology"),
                                   ListHook<&OMSetBlendFactor>(LumaSlot_ID3D12GraphicsCommandList_OMSetBlendFactor, "ID3D12GraphicsCommandList::OMSetBlendFactor"),
                                   ListHook<&OMSetStencilRef>(LumaSlot_ID3D12GraphicsCommandList_OMSetStencilRef, "ID3D12GraphicsCommandList::OMSetStencilRef"),
                                });

   add(Function::ResourceBarrier, {ListHook<&ResourceBarrier>(LumaSlot_ID3D12GraphicsCommandList_ResourceBarrier, "ID3D12GraphicsCommandList::ResourceBarrier")});
   add(Function::Copy, {
                          ListHook<&CopyResource>(LumaSlot_ID3D12GraphicsCommandList_CopyResource, "ID3D12GraphicsCommandList::CopyResource"),
                          ListHook<&CopyTextureRegion>(LumaSlot_ID3D12GraphicsCommandList_CopyTextureRegion, "ID3D12GraphicsCommandList::CopyTextureRegion"),
                          ListHook<&CopyBufferRegion>(LumaSlot_ID3D12GraphicsCommandList_CopyBufferRegion, "ID3D12GraphicsCommandList::CopyBufferRegion"),
                          ListHook<&ResolveSubresource>(LumaSlot_ID3D12GraphicsCommandList_ResolveSubresource, "ID3D12GraphicsCommandList::ResolveSubresource"),
                       });
   add(Function::Clear, {
                           ListHook<&ClearRenderTargetView>(LumaSlot_ID3D12GraphicsCommandList_ClearRenderTargetView, "ID3D12GraphicsCommandList::ClearRenderTargetView"),
                           ListHook<&ClearDepthStencilView<0>>(LumaSlot_ID3D12GraphicsCommandList_ClearDepthStencilView, "ID3D12GraphicsCommandList::ClearDepthStencilView", GUID_NULL, true),
                           ListHook<&ClearDepthStencilView<1>, Vtables::Interface::D3D12GraphicsCommandListVariant>(LumaSlot_ID3D12GraphicsCommandList_ClearDepthStencilView, "ID3D12GraphicsCommandList::ClearDepthStencilView", GUID_NULL, true),
                           ListHook<&ClearUnorderedAccessViewUint<0>>(LumaSlot_ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint, "ID3D12GraphicsCommandList::ClearUnorderedAccessViewUint", GUID_NULL, true),
                           ListHook<&ClearUnorderedAccessViewUint<1>, Vtables::Interface::D3D12GraphicsCommandListVariant>(LumaSlot_ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint, "ID3D12GraphicsCommandList::ClearUnorderedAccessViewUint", GUID_NULL, true),
                           ListHook<&ClearUnorderedAccessViewFloat<0>>(LumaSlot_ID3D12GraphicsCommandList_ClearUnorderedAccessViewFloat, "ID3D12GraphicsCommandList::ClearUnorderedAccessViewFloat", GUID_NULL, true),
                           ListHook<&ClearUnorderedAccessViewFloat<1>, Vtables::Interface::D3D12GraphicsCommandListVariant>(LumaSlot_ID3D12GraphicsCommandList_ClearUnorderedAccessViewFloat, "ID3D12GraphicsCommandList::ClearUnorderedAccessViewFloat", GUID_NULL, true),
                        });

   add(Function::Draw, {
                          ListHook<&DrawInstanced<0>>(LumaSlot_ID3D12GraphicsCommandList_DrawInstanced, "ID3D12GraphicsCommandList::DrawInstanced", GUID_NULL, true),
                          ListHook<&DrawInstanced<1>, Vtables::Interface::D3D12GraphicsCommandListVariant>(LumaSlot_ID3D12GraphicsCommandList_DrawInstanced, "ID3D12GraphicsCommandList::DrawInstanced", GUID_NULL, true),
                          ListHook<&DrawIndexedInstanced<0>>(LumaSlot_ID3D12GraphicsCommandList_DrawIndexedInstanced, "ID3D12GraphicsCommandList::DrawIndexedInstanced", GUID_NULL, true),
                          ListHook<&DrawIndexedInstanced<1>, Vtables::Interface::D3D12GraphicsCommandListVariant>(LumaSlot_ID3D12GraphicsCommandList_DrawIndexedInstanced, "ID3D12GraphicsCommandList::DrawIndexedInstanced", GUID_NULL, true),
                          ListHook<&DispatchMesh<0>>(LumaSlot_ID3D12GraphicsCommandList6_DispatchMesh, "ID3D12GraphicsCommandList6::DispatchMesh", __uuidof(ID3D12GraphicsCommandList6), true),
                          ListHook<&DispatchMesh<1>, Vtables::Interface::D3D12GraphicsCommandListVariant>(LumaSlot_ID3D12GraphicsCommandList6_DispatchMesh, "ID3D12GraphicsCommandList6::DispatchMesh", __uuidof(ID3D12GraphicsCommandList6), true),
                       });
   add(Function::Dispatch, {
                              ListHook<&Dispatch<0>>(LumaSlot_ID3D12GraphicsCommandList_Dispatch, "ID3D12GraphicsCommandList::Dispatch", GUID_NULL, true),
                              ListHook<&Dispatch<1>, Vtables::Interface::D3D12GraphicsCommandListVariant>(LumaSlot_ID3D12GraphicsCommandList_Dispatch, "ID3D12GraphicsCommandList::Dispatch", GUID_NULL, true),
                           });
   add(Function::ExecuteIndirect, {ListHook<&ExecuteIndirect>(LumaSlot_ID3D12GraphicsCommandList_ExecuteIndirect, "ID3D12GraphicsCommandList::ExecuteIndirect")});
   add(Function::ExecuteBundle, {ListHook<&ExecuteBundle>(LumaSlot_ID3D12GraphicsCommandList_ExecuteBundle, "ID3D12GraphicsCommandList::ExecuteBundle")});
   if (!hooks.empty())
      Declare(hooks);
}
} // namespace Hooks
} // namespace Luma
