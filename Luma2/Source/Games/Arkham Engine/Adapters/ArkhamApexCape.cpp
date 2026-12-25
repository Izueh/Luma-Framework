#ifndef _WIN64
#include "ArkhamApexCape.hpp"
#include "Engine/UE3/ObjectVelocity.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include <safetyhook.hpp>
#include <cstring>

namespace Luma::Game::Arkham::ApexCape {
namespace {

namespace Db = Resources::Database;
uintptr_t clothing_vtable;
SafetyHookInline mesh_hook;
thread_local uintptr_t clothing;
constexpr GUID stream_key{0xc13677d7, 0xcfbe, 0x4edb, {0x86, 0x43, 0xf8, 0x20, 0x42, 0x16, 0x1a, 0x52}};

// Shared thiscall leaf for both the direct and virtual policy paths (ret 4).
void __fastcall DrawMesh(uintptr_t policy, uintptr_t, uintptr_t element)
{
   const auto prior = clothing;
   clothing = 0;
   if (Engine::UE3::UE3RendererHooks::CurrentPhase() == Engine::UE3::Phase::Scene && element)
   {
      auto factory = *reinterpret_cast<const uintptr_t*>(element + 0x84);
      if (factory && *reinterpret_cast<const uintptr_t*>(factory) == clothing_vtable)
         clothing = factory;
   }
   mesh_hook.unsafe_thiscall<void>(policy, element);
   clothing = prior;
}
} // namespace

bool Install(const Engine::UE3::UE3Discovery& image, uintptr_t draw_mesh)
{
   // Both versions construct the clothing variant first. The destination
   // member differs, but the relocated vtable is the immediate of mov [ebx].
   auto ctor = image.Unique({"85 DB 74 16 56 8B CB E8 ?? ?? ?? ?? C7 03 ?? ?? ?? ?? 89 5E ?? E9 ?? ?? ?? ?? 33 DB 89 5E ?? E9 ?? ?? ?? ?? C7 44 24 20 01 00 00 00"});
   if (!ctor)
      return false;
   std::memcpy(&clothing_vtable, reinterpret_cast<void*>(ctor + 14), sizeof(clothing_vtable));
   if (!clothing_vtable || !draw_mesh)
      return false;
   mesh_hook = safetyhook::create_inline(reinterpret_cast<void*>(draw_mesh), DrawMesh, SafetyHookInline::StartDisabled);
   return mesh_hook && mesh_hook.enable().has_value();
}

uint64_t PaletteKey(uintptr_t factory)
{
   // SetMesh has already sliced the 48-byte poses by first/count and
   // uploaded them to b3. Snapshot that exact draw in BoneHistory, avoiding
   // retention of a CPU pose pointer across simulation/render threads.
   if (*reinterpret_cast<const uintptr_t*>(factory) != clothing_vtable)
      return factory;
   const uintptr_t resource = *reinterpret_cast<const uintptr_t*>(factory + 0x21C);
   if (!resource)
      return 0;
   const auto* range = reinterpret_cast<const uint32_t*>(resource + 0x28);
   if (!range[1] || range[1] > 75)
      return 0;
   return (uint64_t(resource) << 32) | factory;
}

void History::Advance()
{
   std::erase_if(sections, [](const auto& pair) { return !pair.second.seen; });
   for (auto& [key, section] : sections)
   {
      std::swap(section.current, section.previous);
      section.seen = false;
   }
}

void History::Capture(const D3D11::Call& call, ID3D11Resource* depth)
{
   if (!clothing || !depth || !call.draw || call.draw->function != Hooks::D3D11::Function::DrawIndexed ||
      call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || call.hashes[size_t(ShaderStage::Geometry)] ||
      call.hashes[size_t(ShaderStage::Domain)])
      return;
   const auto& draw = *call.draw;
   const UINT count = draw.vertex_or_index_count;
   if (!count || count % 3 || count > 1024 * 1024)
      return;
   auto* ctx = call.context;
   Hooks::Scope::Guard guard;
   D3D11_PRIMITIVE_TOPOLOGY topology;
   ctx->IAGetPrimitiveTopology(&topology);
   if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
      return;
   Ptr<ID3D11DepthStencilView> dsv;
   Ptr<ID3D11Resource> bound;
   ctx->OMGetRenderTargets(0, nullptr, &dsv);
   if (dsv)
      dsv->GetResource(&bound);
   if (bound.Get() != depth)
      return;
   Ptr<ID3D11VertexShader> vertex;
   ctx->VSGetShader(&vertex, nullptr, nullptr);
   if (!vertex)
      return;
   const auto& rect = Engine::UE3::UE3RendererHooks::CurrentView().rect;
   D3D11_VIEWPORT viewport{};
   UINT viewport_count = 1;
   ctx->RSGetViewports(&viewport_count, &viewport);
   if (viewport_count != 1 || viewport.TopLeftX || viewport.TopLeftY || viewport.Width != rect.x || viewport.Height != rect.y)
      return;
   const auto resource = *reinterpret_cast<const uintptr_t*>(clothing + 0x21C);
   if (!resource)
      return;
   const auto* range = reinterpret_cast<const uint32_t*>(resource + 0x28);
   Key key{(uint64_t(resource) << 32) | clothing, range[0], range[1], draw.base_vertex, draw.start_vertex_or_index, count};
   auto& section = sections[key];
   if (section.seen)
      return;
   // With a VS blob D3D11 builds a pass-through GS from its actual output
   // signature. Capture the original clip positions, including dynamic VB motion.
   Ptr<ID3D11GeometryShader> stream;
   UINT bytes = sizeof(ID3D11GeometryShader*);
   if (FAILED(vertex->GetPrivateData(stream_key, &bytes, stream.GetAddressOf())))
   {
      // UseLumaDXP retains the original shader bytecode in all configurations.
      const auto* shader = Shaders::Database::Find(call.hashes[size_t(ShaderStage::Vertex)]);
      if (!shader || shader->bytecode.empty() || call.variant_stages.Has(ShaderStage::Vertex))
         return;
      const auto& code = shader->bytecode;
      const D3D11_SO_DECLARATION_ENTRY position{0, "SV_Position", 0, 0, 4, 0};
      constexpr UINT stride = 16;
      if (FAILED(call.device->CreateGeometryShaderWithStreamOutput(code.data(), code.size(), &position, 1, &stride, 1,
             D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &stream)))
         return;
      vertex->SetPrivateDataInterface(stream_key, stream.Get());
   }
   if (!stream)
      return;
   auto& current = section.current;
   if (!current.view)
   {
      D3D11_BUFFER_DESC desc{count * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_SHADER_RESOURCE};
      D3D11_SHADER_RESOURCE_VIEW_DESC view{};
      view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
      view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
      view.Buffer.NumElements = count;
      if (FAILED(call.device->CreateBuffer(&desc, nullptr, current.buffer.ReleaseAndGetAddressOf())) ||
         FAILED(call.device->CreateShaderResourceView(current.buffer.Get(), &view, &current.view)))
         return;
   }
   ID3D11Buffer* targets[D3D11_SO_BUFFER_SLOT_COUNT]{};
   ctx->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, targets);
   bool busy = false;
   for (auto* target : targets)
      if (target)
      {
         busy = true;
         target->Release();
      }
   Ptr<ID3D11GeometryShader> gs;
   ctx->GSGetShader(&gs, nullptr, nullptr);
   if (busy || gs)
      return;
   ctx->RSGetState(section.rasterizer.ReleaseAndGetAddressOf());
   constexpr UINT offset = 0;
   ctx->GSSetShader(stream.Get(), nullptr, 0);
   ctx->SOSetTargets(1, current.buffer.GetAddressOf(), &offset);
   ctx->DrawIndexed(count, draw.start_vertex_or_index, draw.base_vertex);
   ctx->SOSetTargets(0, nullptr, nullptr);
   ctx->GSSetShader(nullptr, nullptr, 0);
   section.seen = true;
}

History::Ptr<ID3D11ShaderResourceView> History::Replay(ID3D11Device* device, ID3D11DeviceContext* ctx,
   Engine::UE3::ObjectVelocity& velocity, Math::uint2 output, Math::uint2 size)
{
   if (!velocity.scene_depth || !std::ranges::any_of(sections, [](const auto& e) { return e.second.seen && e.second.previous.view; }))
      return nullptr;
   auto* vs = Db::D3D11::GetShader(device, "Arkham_CapePositions"_h);
   auto* ps = Db::D3D11::GetShader(device, "Arkham_CapeVelocity"_h);
   Ptr<ID3D11VertexShader> vertex;
   Ptr<ID3D11PixelShader> pixel;
   if (!vs || !ps || FAILED(vs->object.As(&vertex)) || FAILED(ps->object.As(&pixel)))
      return nullptr;
   auto mask = Db::GetTexture(device, "arkham_screen_motion"_h, output.x, output.y, DXGI_FORMAT_R8_UNORM,
      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
   if (!mask || !mask->rtv || !mask->srv)
      return nullptr;
   const auto rtv = velocity.Target(device, ctx, output);
   if (!rtv)
      return nullptr;
   Draw::D3D11::StateStack saved{.mask = {.shaders = Shaders::GRAPHICS_STAGES,
                                    .shader_resources = {ShaderStage::Vertex},
                                    .shader_resource_slots = {0, 2},
                                    .targets = true,
                                    .blend = true,
                                    .depth = true,
                                    .rasterizer = true,
                                    .viewports = true,
                                    .input_assembler = true}};
   Draw::D3D11::Save(ctx, saved);
   constexpr float clear[4]{};
   ctx->ClearRenderTargetView(mask->rtv.Get(), clear);
   ID3D11RenderTargetView* targets[] = {rtv.Get(), mask->rtv.Get()};
   ctx->OMSetRenderTargets(2, targets, velocity.scene_depth.Get());
   ctx->OMSetDepthStencilState(velocity.test.Get(), 0);
   ctx->OMSetBlendState(nullptr, nullptr, ~0u);
   ctx->IASetInputLayout(nullptr);
   ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ctx->VSSetShader(vertex.Get(), nullptr, 0);
   ctx->HSSetShader(nullptr, nullptr, 0);
   ctx->DSSetShader(nullptr, nullptr, 0);
   ctx->GSSetShader(nullptr, nullptr, 0);
   ctx->PSSetShader(pixel.Get(), nullptr, 0);
   D3D11_VIEWPORT viewport{0, 0, float(size.x), float(size.y), 0, 1};
   D3D11_RECT scissor{0, 0, LONG(size.x), LONG(size.y)};
   ctx->RSSetViewports(1, &viewport);
   ctx->RSSetScissorRects(1, &scissor);
   for (const auto& [key, section] : sections)
   {
      if (!section.seen || !section.previous.view)
         continue;
      ID3D11ShaderResourceView* poses[] = {section.current.view.Get(), section.previous.view.Get()};
      ctx->VSSetShaderResources(0, 2, poses);
      ctx->RSSetState(section.rasterizer.Get());
      ctx->Draw(std::get<5>(key), 0);
   }
   Draw::D3D11::Restore(ctx, saved);
   return mask->srv;
}
} // namespace Luma::Game::Arkham::ApexCape
#endif
