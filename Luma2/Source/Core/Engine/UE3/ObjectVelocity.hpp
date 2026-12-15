#pragma once

#include "Draw/Draw.hpp"
#include "Engine/UE3/BoneHistory.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Shaders/ShaderContainer.hpp"

namespace Luma::Engine::UE3 {
// Replay only the geometry subset of RenderVelocities. Native color, resolve,
// downsampled depth, radial blur and material constants remain the game's.
struct ObjectVelocity
{
   template <class T>
   using Ptr = Microsoft::WRL::ComPtr<T>;
   BoneHistory history;
   Ptr<ID3D11DepthStencilView> scene_depth;
   Ptr<ID3D11DepthStencilState> test;
   Ptr<ID3D11DepthStencilState> test_less_equal;
   Ptr<ID3D11ShaderResourceView> objects;

   static constexpr GUID layout_key{0x79cc349b, 0x1317, 0x41d8, {0xad, 0xec, 0x8b, 0xb9, 0xc4, 0xa8, 0x74, 0x62}};
   static constexpr GUID masked_key{0xa2277c58, 0xa4d6, 0x4ab3, {0x99, 0xf2, 0xff, 0x72, 0x3b, 0xd7, 0x34, 0x81}};
   enum class Layout
   {
      Clip,
      Screen,
      MaskedScreen,
      DgVoodooScreen,
      DgVoodooMasked
   };

   static void Classify(ID3D11Device* device, ShaderStage stage, uint32_t, std::span<const uint8_t> code, ID3D11DeviceChild* shader)
   {
      if (stage == ShaderStage::Vertex && shader)
         BoneHistory::Classify(device, code, shader);
      if (stage != ShaderStage::Pixel || !shader)
         return;
      const auto signature = Shaders::Container::GetSignature(code);
      auto input = [&](unsigned reg, unsigned index, unsigned mask) {
         for (const auto& e : signature.inputs)
            if (e.reg == reg && e.semantic == "TEXCOORD" && e.index == index && e.component_type == D3D_REGISTER_COMPONENT_FLOAT32 &&
               (e.mask & mask) == mask && (e.used & mask) == mask)
               return true;
         return false;
      };
      Layout layout;
      if (input(0, 6, 15) && input(1, 7, 1))
         layout = Layout::Clip;
      else if (input(0, 6, 3))
         layout = Layout::Screen;
      else if (input(0, 0, 3) && input(1, 6, 3))
         layout = Layout::MaskedScreen;
      // dgVoodoo2 2.87.6 maps TEXCOORD0/6 to v5/v11. Never replay
      // a cutout with the unmasked shader if its material recipe fails.
      else if (input(5, 0, 3) && input(11, 6, 3))
      {
#if LUMA_USE_DXP
         static const auto recipe = ReplayShader::Load(L"../Recipes/UE3/SM5/PS/ue3_dg_velocity.recipe.yml", "ue3_dg_velocity_ps");
         if (!recipe)
            return;
         auto result = recipe->Execute(code);
         if (!result || !result->modified || !ReplayShader::Applied(*result, "raw_velocity"))
            return;
         Hooks::Scope::Guard guard;
         Ptr<ID3D11PixelShader> replay;
         const auto& bytes = result->output_bytes;
         if (FAILED(device->CreatePixelShader(bytes.data(), bytes.size(), nullptr, &replay)) ||
            FAILED(shader->SetPrivateDataInterface(masked_key, replay.Get())))
            return;
         layout = Layout::DgVoodooMasked;
#else
         return;
#endif
      }
      else if (input(11, 6, 3))
         layout = Layout::DgVoodooScreen;
      else
         return;
      shader->SetPrivateData(layout_key, sizeof(layout), &layout);
   }

   void SetDepth(ID3D11Device* device, ID3D11DepthStencilView* source, ID3D11Resource* texture)
   {
      D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
      source->GetDesc(&desc);
      desc.Flags = D3D11_DSV_READ_ONLY_DEPTH;
      if (desc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT || desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
         desc.Flags |= D3D11_DSV_READ_ONLY_STENCIL;
      device->CreateDepthStencilView(texture, &desc, scene_depth.ReleaseAndGetAddressOf());
   }

   ID3D11RenderTargetView* Target(ID3D11Device* device, ID3D11DeviceContext* context, Math::uint2 output)
   {
      namespace Db = Resources::Database;
      if (!test)
      {
         D3D11_DEPTH_STENCIL_DESC desc{};
         desc.DepthEnable = TRUE;
         desc.DepthFunc = D3D11_COMPARISON_EQUAL;
         desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
         if (FAILED(device->CreateDepthStencilState(&desc, &test)))
            return nullptr;
         desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
         if (FAILED(device->CreateDepthStencilState(&desc, &test_less_equal)))
            return nullptr;
      }
      // Match the scene DSV allocation. Only the active render rectangle is read.
      auto target = Db::GetTexture(device, "ue3_object_velocity"_h, output.x, output.y, DXGI_FORMAT_R16G16_FLOAT,
         D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
      if (!target || !target->rtv || !target->srv)
         return nullptr;
      if (objects.Get() != target->srv)
      {
         constexpr float clear[4] = {8.f, 8.f, 0.f, 0.f};
         context->ClearRenderTargetView(target->rtv, clear);
         objects = target->srv;
      }
      return target->rtv;
   }

   void Replay(const Game::D3D11::Call& call, Math::uint2 output, Math::float4 rect, bool screen,
      uint64_t factory)
   {
      using Function = Hooks::D3D11::Function;
      namespace Db = Resources::Database;
      const auto& d = *call.draw;
      if (!scene_depth || (d.function != Function::DrawIndexed && d.function != Function::DrawIndexedInstanced))
         return;
      Hooks::Scope::Guard guard;
      auto* context = call.context;
      Ptr<ID3D11PixelShader> original;
      context->PSGetShader(&original, nullptr, nullptr);
      Layout layout{};
      UINT bytes = sizeof(layout);
      if (!original || FAILED(original->GetPrivateData(layout_key, &bytes, &layout)) || screen != (layout != Layout::Clip))
         return;
      Ptr<ID3D11PixelShader> pixel;
      if (layout == Layout::DgVoodooMasked)
      {
         bytes = sizeof(ID3D11PixelShader*);
         if (FAILED(original->GetPrivateData(masked_key, &bytes, pixel.GetAddressOf())) || !pixel)
            return;
      }
      else
      {
         const auto shader = Db::D3D11::GetShader(call.device, layout == Layout::Clip ? "Luma_UE3_ObjectVelocity"_h : layout == Layout::Screen ? "Luma_UE3_ScreenVelocity"_h
               : layout == Layout::MaskedScreen                                                                                                ? "Luma_UE3_MaskedScreenVelocity"_h
                                                                                                                                               : "Luma_UE3_DgVoodooScreenVelocity"_h);
         if (!shader || FAILED(shader->object.As(&pixel)))
            return;
      }
      auto* rtv = Target(call.device, context, output);
      if (!rtv)
         return;
      Draw::D3D11::StateStack saved{.mask = {.shaders = Draw::VERTEX_AND_PIXEL,
                                       .constant_buffers = {ShaderStage::Vertex},
                                       .constant_buffer_slots = {.first = 4, .count = 2},
                                       .targets = true,
                                       .blend = true,
                                       .depth = true,
                                       .viewports = true}};
      Draw::D3D11::Save(context, saved);
      history.Bind(call, factory);
      D3D11_RECT scissor{0, 0, LONG(rect.x), LONG(rect.y)};
      context->RSSetScissorRects(1, &scissor);
      // Full-size dgVoodoo2 velocity draws already have the translated
      // viewport. Preserve its half-pixel offset for the depth-equal replay.
      if (!screen)
      {
         D3D11_VIEWPORT viewport{0, 0, rect.x, rect.y, 0, 1};
         context->RSSetViewports(1, &viewport);
      }
      context->OMSetRenderTargets(1, &rtv, scene_depth.Get());
      context->OMSetDepthStencilState((screen ? test_less_equal : test).Get(), 0);
      context->OMSetBlendState(nullptr, nullptr, ~0u);
      context->PSSetShader(pixel.Get(), nullptr, 0);
      if (d.function == Function::DrawIndexedInstanced)
         context->DrawIndexedInstanced(d.vertex_or_index_count, d.instance_count, d.start_vertex_or_index, d.base_vertex, d.start_instance);
      else
         context->DrawIndexed(d.vertex_or_index_count, d.start_vertex_or_index, d.base_vertex);
      Draw::D3D11::Restore(context, saved);
   }
};
} // namespace Luma::Engine::UE3
