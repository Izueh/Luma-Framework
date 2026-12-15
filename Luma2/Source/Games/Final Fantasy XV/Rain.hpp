#pragma once
#include "Luma.hpp"

namespace Luma::Game {
using Microsoft::WRL::ComPtr;
enum class RainComposition
{
   AfterAA,
   AfterDoF
};

// Extract native rain at its original depth-tested draw, preserving background
// motion vectors and stencil. Reinsert it after AA or after the game DoF.
struct RainLayer
{
   ComPtr<ID3D11BlendState> capture_blend, composite_blend;
   ComPtr<ID3D11SamplerState> sampler;
   UINT width = 0, height = 0;
   RainComposition composition = RainComposition::AfterAA;
   bool pending = false;
   bool capture_closed = false;
   bool resolved = false;
   float jitter_x = 0.f, jitter_y = 0.f; // UV, native TAA jitter

   void ResetFrame()
   {
      pending = capture_closed = resolved = false;
      jitter_x = jitter_y = 0.f;
   }

   bool WantsComposition(RainComposition timing) const
   {
      return pending && resolved && composition == timing;
   }

   bool Prepare(ID3D11Device* device, UINT w, UINT h)
   {
      if (!capture_blend)
      {
         D3D11_BLEND_DESC desc = {};
         auto& rt = desc.RenderTarget[0];
         rt.BlendEnable = TRUE;
         rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE;
         rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
         rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
         rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
         desc.IndependentBlendEnable = TRUE;
         desc.RenderTarget[1] = rt;
         desc.RenderTarget[1].BlendEnable = FALSE;
         desc.RenderTarget[1].RenderTargetWriteMask = 0;
         if (FAILED(device->CreateBlendState(&desc, &capture_blend))) return false;
      }
      if (!composite_blend)
      {
         D3D11_BLEND_DESC desc;
         capture_blend->GetDesc(&desc);
         // The scene's alpha can carry unrelated post-processing information.
         desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
         if (FAILED(device->CreateBlendState(&desc, &composite_blend))) return false;
      }
      if (!sampler)
      {
         D3D11_SAMPLER_DESC desc = {};
         desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
         desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
         desc.MaxLOD = D3D11_FLOAT32_MAX;
         if (FAILED(device->CreateSamplerState(&desc, &sampler))) return false;
      }
      if (pending && (width != w || height != h)) return false;
      width = w;
      height = h;
      return true;
   }

   bool Capture(const Luma::Game::D3D11::Call& call, RainComposition timing)
   {
      auto* context = call.context;
      auto* device = call.device;
      if (capture_closed || !Luma::Resources::Database::HasShader(device, "Luma_RainComposite"_h) || !Luma::Resources::Database::HasShader(device, "Luma_Copy_VS"_h)) return false;
      ComPtr<ID3D11RenderTargetView> originals[8];
      ID3D11RenderTargetView* raw[8] = {};
      ComPtr<ID3D11DepthStencilView> dsv;
      context->OMGetRenderTargets(8, raw, &dsv);
      for (UINT i = 0; i < 8; ++i)
         originals[i].Attach(raw[i]);
      for (UINT i = 2; i < 8; ++i)
         if (raw[i]) return false;
      if (!raw[0] || !raw[1] || !dsv) return false;
      ComPtr<ID3D11Resource> resource;
      ComPtr<ID3D11Texture2D> scene;
      raw[0]->GetResource(&resource);
      if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&scene)))) return false;
      D3D11_TEXTURE2D_DESC desc;
      scene->GetDesc(&desc);
      D3D11_RENDER_TARGET_VIEW_DESC view;
      raw[0]->GetDesc(&view);
      if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || view.Texture2D.MipSlice != 0)
         return false;

      ComPtr<ID3D11BlendState> blend;
      FLOAT factor[4];
      UINT sample_mask;
      context->OMGetBlendState(&blend, factor, &sample_mask);
      if (!blend) return false;
      D3D11_BLEND_DESC blend_desc;
      blend->GetDesc(&blend_desc);
      const auto& color = blend_desc.RenderTarget[0];
      if (blend_desc.AlphaToCoverageEnable || !color.BlendEnable || color.SrcBlend != D3D11_BLEND_ONE ||
         color.DestBlend != D3D11_BLEND_INV_SRC_ALPHA || color.BlendOp != D3D11_BLEND_OP_ADD || (color.RenderTargetWriteMask & 7) != 7)
         return false;
      ComPtr<ID3D11DepthStencilState> depth, read_only_depth;
      UINT reference;
      context->OMGetDepthStencilState(&depth, &reference);
      if (!depth) return false;
      D3D11_DEPTH_STENCIL_DESC depth_desc;
      depth->GetDesc(&depth_desc);
      if (depth_desc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO) return false;
      depth_desc.StencilWriteMask = 0;
      if (FAILED(device->CreateDepthStencilState(&depth_desc, &read_only_depth))) return false;
      if (!Prepare(device, desc.Width, desc.Height)) return false;

      auto layer = Luma::Resources::Database::GetTexture(device, "ffxv_rain"_h, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
      if (!layer) return false;
      if (!pending || layer->created)
      {
         const FLOAT clear[4] = {};
         context->ClearRenderTargetView(layer->rtv, clear);
         composition = timing;
      }
      ID3D11RenderTargetView* targets[] = {layer->rtv, raw[1]};
      // Disable velocity writes and accumulate premultiplied color/opacity.
      context->OMSetRenderTargets(2, targets, dsv.Get());
      context->OMSetBlendState(capture_blend.Get(), factor, sample_mask);
      context->OMSetDepthStencilState(read_only_depth.Get(), reference);
      Luma::Draw::RunOriginal(call);
      pending = true;
      context->OMSetRenderTargets(8, raw, dsv.Get());
      context->OMSetBlendState(blend.Get(), factor, sample_mask);
      context->OMSetDepthStencilState(depth.Get(), reference);
      return true;
   }

   void Composite(const Luma::Game::D3D11::Call& call, ID3D11RenderTargetView* target, Luma::Math::uint2 size)
   {
      if (!pending || !target) return;
      const auto layer = Luma::Resources::Database::FindTexture(call.device, "ffxv_rain"_h);
      if (layer && Luma::Draw::D3D11::DrawFullscreen(call.context, {.shaders = {.name = "Rain Composite", .vertex_shader = "Luma_Copy_VS"_h, .pixel_shader = "Luma_RainComposite"_h, .custom = {size.x, size.y, jitter_x, jitter_y}}, .source = layer->srv, .target = target, .sampler = sampler.Get(), .blend = composite_blend.Get(), .state_mask = Luma::Draw::EXTENDED_GRAPHICS}))
         pending = false;
   }
};
} // namespace Luma::Game
