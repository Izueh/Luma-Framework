#include "Resources/D3D11/D3D11Utilities.hpp"

#include "Draw/D3D11/D3D11Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"

namespace Luma::Resources::Utilities::D3D11 {
namespace {
using Microsoft::WRL::ComPtr;

template <class Texture>
bool Dispatch(ID3D11DeviceContext* context, uint64_t hash, Texture* target, std::type_identity_t<Texture*> source = nullptr)
{
   if (!Settings::IsEnabled() || !context || !target || source == target) return false;
   constexpr bool lut = std::is_same_v<Texture, ID3D11Texture3D>;
   const bool mips = hash == "Luma_GenerateSanitizedMip_CS"_h;
   using Desc = std::conditional_t<lut, D3D11_TEXTURE3D_DESC, D3D11_TEXTURE2D_DESC>;
   Desc desc;
   target->GetDesc(&desc);
   if (!(desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) return false;
   UINT depth = 1;
   if constexpr (lut)
   {
      depth = desc.Depth;
      if (desc.Width < 2 || desc.Height < 2 || depth < 2) return false;
   }
   else if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1)
      return false;
   Hooks::Scope::Guard scope;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (!source)
   {
      D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support = {desc.Format};
      if (FAILED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) ||
         !(support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) return false;
   }
   auto* shader = Database::D3D11::GetShader(device.Get(), hash);
   if (!shader || !shader->object) return false;
   ComPtr<ID3D11ShaderResourceView> srv;
   if (source)
   {
      Desc input;
      source->GetDesc(&input);
      if (input.Width != desc.Width || input.Height != desc.Height || !(input.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return false;
      if constexpr (lut)
      {
         if (input.Depth != depth) return false;
      }
      else if (input.ArraySize != 1 || input.SampleDesc.Count != 1)
         return false;
      if (FAILED(device->CreateShaderResourceView(source, nullptr, &srv))) return false;
   }
   ComPtr<ID3D11SamplerState> sampler;
   if constexpr (lut)
   {
      D3D11_SAMPLER_DESC sd = {};
      sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
      sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      sd.MaxAnisotropy = 1;
      sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
      if (FAILED(device->CreateSamplerState(&sd, &sampler))) return false;
   }
   const UINT levels = mips ? desc.MipLevels : 1;
   if (mips && levels == 1) return true;
   std::array<ComPtr<ID3D11UnorderedAccessView>, D3D11_REQ_MIP_LEVELS> views;
   for (UINT i = 0; i < levels; ++i)
   {
      D3D11_UNORDERED_ACCESS_VIEW_DESC view = {};
      view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
      view.Format = desc.Format;
      view.Texture2D.MipSlice = i;
      if constexpr (lut)
      {
         view.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
         view.Texture3D = {0, 0, depth};
      }
      if (FAILED(device->CreateUnorderedAccessView(target, &view, &views[i]))) return false;
   }
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   stack.mask.shader_resources |= Shaders::GRAPHICS_STAGES;
   stack.mask.targets = true;
   stack.mask.unordered_access.Set(ShaderStage::Pixel);
   stack.mask.constant_buffers = {};
   stack.mask.sampler_slots = {0, 1};
   stack.mask.shaders = {};
   ComPtr<ID3D11ComputeShader> previous;
   ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES] = {};
   UINT count = D3D11_SHADER_MAX_INTERFACES;
   context->CSGetShader(&previous, instances, &count);
   Draw::D3D11::Save(context, stack);
   // A scene input may still be bound for writing by the game's last dispatch.
   ID3D11UnorderedAccessView* unbound[D3D11_1_UAV_SLOT_COUNT] = {};
   const UINT slots = UINT(stack.stages[size_t(ShaderStage::Compute)].unordered_access.size());
   context->CSSetUnorderedAccessViews(0, slots, unbound, nullptr);
   context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, slots, unbound, nullptr);
   context->CSSetShader(static_cast<ID3D11ComputeShader*>(shader->object.Get()), nullptr, 0);
   if (sampler) context->CSSetSamplers(0, 1, sampler.GetAddressOf());
   if (srv) context->CSSetShaderResources(0, 1, srv.GetAddressOf());
   for (UINT i = mips ? 1 : 0; i < levels; ++i)
   {
      ID3D11UnorderedAccessView* outputs[] = {views[mips ? i - 1 : i].Get(), mips ? views[i].Get() : nullptr};
      context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
      context->Dispatch((std::max(1u, desc.Width >> i) + 7) / 8, (std::max(1u, desc.Height >> i) + 7) / 8, (depth + 7) / 8);
      ID3D11UnorderedAccessView* empty[2] = {};
      context->CSSetUnorderedAccessViews(0, 2, empty, nullptr);
   }
   Draw::D3D11::Restore(context, stack);
   context->CSSetShader(previous.Get(), instances, count);
   for (UINT i = 0; i < count; ++i)
      if (instances[i]) instances[i]->Release();
   return true;
}
} // namespace

bool Copy(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target)
{
   Hooks::Scope::Guard scope;
   auto mask = Draw::FULL_GRAPHICS;
   mask.shaders = Shaders::GRAPHICS_STAGES;
   mask.shader_resources = Shaders::GRAPHICS_STAGES | Shaders::COMPUTE_STAGES;
   return context && source && target && Draw::D3D11::Copy(context, source, target, {.state_mask = mask});
}

bool SanitizeRGBA(ID3D11DeviceContext* context, ID3D11Texture2D* texture) { return Dispatch(context, "Luma_SanitizeRGBA_CS"_h, texture); }

bool SanitizeAlpha(ID3D11DeviceContext* context, ID3D11Texture2D* texture) { return Dispatch(context, "Luma_SanitizeAlpha"_h, texture); }

bool GenerateSanitizedMips(ID3D11DeviceContext* context, ID3D11Texture2D* texture) { return Dispatch(context, "Luma_GenerateSanitizedMip_CS"_h, texture); }

bool KarisAverage(ID3D11DeviceContext* context, ID3D11Texture2D* source, ID3D11Texture2D* target) { return source && Dispatch(context, "Luma_KarisAverage"_h, target, source); }

bool NormalizeLUT3D(ID3D11DeviceContext* context, ID3D11Texture3D* source, ID3D11Texture3D* target) { return source && Dispatch(context, "Luma_NormalizeLUT3D"_h, target, source); }
} // namespace Luma::Resources::Utilities::D3D11
