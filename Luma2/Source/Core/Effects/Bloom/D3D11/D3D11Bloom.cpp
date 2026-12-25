#include "Effects/Bloom/D3D11/D3D11Bloom.hpp"
#include "Effects/Bloom/BloomModule.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/D3D11/D3D11Stages.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Trace/Trace.hpp"
#include <mutex>

namespace Luma::Effects::Bloom::D3D11 {
namespace {

using Microsoft::WRL::ComPtr;
namespace DB = Resources::Database;

// StateStack saves shader objects alone. Preserve the game's dynamic linkage instances as well.
template <ShaderStage Stage>
struct SavedShader
{
   using Traits = Hooks::D3D11::StageTraits<Stage>;
   ID3D11DeviceContext* context;
   ComPtr<typename Traits::Shader> shader;
   ID3D11ClassInstance* instances[D3D11_SHADER_MAX_INTERFACES] = {};
   UINT count = D3D11_SHADER_MAX_INTERFACES;

   explicit SavedShader(ID3D11DeviceContext* ctx) : context(ctx)
   {
      (context->*Traits::GetShader)(&shader, instances, &count);
   }

   ~SavedShader()
   {
      (context->*Traits::SetShader)(shader.Get(), instances, count);
      for (UINT i = 0; i < count; ++i)
         if (instances[i]) instances[i]->Release();
   }
};

struct DeviceState
{
   std::mutex mutex;
   ComPtr<ID3D11SamplerState> sampler;
};

Math::uint2 Size(ID3D11Resource* resource, UINT mip)
{
   D3D11_TEXTURE2D_DESC desc;
   static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
   return {std::max(1u, desc.Width >> mip), std::max(1u, desc.Height >> mip)};
}

bool Run(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, ID3D11ShaderResourceView** result, const Params& p)
{
   if (!IsEnabled() || !Settings::IsEnabled() || !context || !source) return false;
   Hooks::Scope::Guard scope;
   D3D11_SHADER_RESOURCE_VIEW_DESC srv;
   source->GetDesc(&srv);
   if (srv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return false;
   ComPtr<ID3D11Resource> input, output;
   source->GetResource(&input);
   Math::uint2 size = {};
   if (target)
   {
      D3D11_RENDER_TARGET_VIEW_DESC rtv;
      target->GetDesc(&rtv);
      target->GetResource(&output);
      if (rtv.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || input == output) return false;
      size = Size(output.Get(), rtv.Texture2D.MipSlice);
   }
   const auto plan = Plan(p, Size(input.Get(), srv.Texture2D.MostDetailedMip), size);
   if (!plan.count) return false;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   auto* state = Hooks::Lifetime::GetOrCreateStateCached<DeviceState>(device.Get());
   if (!state) return false;
   std::scoped_lock lock(state->mutex);
   if (!state->sampler)
   {
      D3D11_SAMPLER_DESC desc = {};
      desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.MaxAnisotropy = 1;
      desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
      if (FAILED(device->CreateSamplerState(&desc, &state->sampler))) return false;
   }
   const auto* vs = DB::D3D11::GetShader(device.Get(), "Bloom_VS"_h);
   if (!vs || !vs->object) return false;
   std::array<DB::D3D11::Texture, TARGET + 1> textures = {};
   textures[SOURCE].srv = source;
   textures[TARGET].rtv = target;
   Luma::Draw::D3D11::StateStack stack{.mask = Luma::Draw::FULL_GRAPHICS};
   SavedShader<ShaderStage::Vertex> vertex(context);
   SavedShader<ShaderStage::Hull> hull(context);
   SavedShader<ShaderStage::Domain> domain(context);
   SavedShader<ShaderStage::Geometry> geometry(context);
   SavedShader<ShaderStage::Pixel> pixel(context);
   stack.mask.shaders = {};
   stack.mask.unordered_access.Set(ShaderStage::Compute);
   stack.mask.shader_resources = Shaders::GRAPHICS_STAGES | Shaders::COMPUTE_STAGES;
   stack.mask.sampler_slots = {0, 1};
   Luma::Draw::D3D11::Save(context, stack);
   // A scene input may still be bound for writing by the game's last dispatch.
   ID3D11UnorderedAccessView* unbound[D3D11_1_UAV_SLOT_COUNT] = {};
   const UINT slots = UINT(stack.stages[size_t(ShaderStage::Compute)].unordered_access.size());
   context->CSSetUnorderedAccessViews(0, slots, unbound, nullptr);
   context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, slots, unbound, nullptr);
   context->RSSetState(nullptr);
   context->IASetInputLayout(nullptr);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   context->HSSetShader(nullptr, nullptr, 0);
   context->DSSetShader(nullptr, nullptr, 0);
   context->GSSetShader(nullptr, nullptr, 0);
   context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
   context->OMSetDepthStencilState(nullptr, 0);
   context->PSSetSamplers(0, 1, state->sampler.GetAddressOf());
   context->VSSetShader(static_cast<ID3D11VertexShader*>(vs->object.Get()), nullptr, 0);

   const auto draw = [&](const Pass& pass) {
      const auto* ps = DB::D3D11::GetShader(device.Get(), pass.shader);
      if (!ps || !ps->object || !DB::D3D11::BindRequested(context, ShaderStage::Pixel, *ps->compiled, pass.custom)) return false;
      if (pass.output != TARGET)
      {
         const auto texture = DB::GetTexture(device.Get(), Entry(pass.output), pass.size.x, pass.size.y, FORMAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
         if (!texture || texture->resource.Get() == input.Get() || texture->resource.Get() == output.Get()) return false;
         textures[pass.output] = *texture;
      }
      const D3D11_VIEWPORT viewport = {0, 0, float(pass.size.x), float(pass.size.y), 0, 1};
      context->RSSetViewports(1, &viewport);
      context->OMSetRenderTargets(1, textures[pass.output].rtv.GetAddressOf(), nullptr);
      ID3D11ShaderResourceView* inputs[] = {textures[pass.first].srv.Get(), pass.second == SOURCE ? nullptr : textures[pass.second].srv.Get()};
      context->PSSetShaderResources(0, 2, inputs);
      context->PSSetShader(static_cast<ID3D11PixelShader*>(ps->object.Get()), nullptr, 0);
      context->Draw(4, 0);
      Trace::Capture::RecordLumaPass(context, DB::GetName(pass.shader), pass.shader);
      return true;
   };
   bool ok = true;
   for (unsigned i = 0; i < plan.count && ok; ++i)
      ok = draw(plan.passes[i]);
   Luma::Draw::D3D11::Restore(context, stack);
   if (ok && result)
   {
      *result = textures[plan.result].srv.Get();
      (*result)->AddRef();
   }
   return ok;
}
} // namespace

bool Draw(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, const Params& params)
{
   return target && Run(context, source, target, nullptr, params);
}

bool GeneratePyramid(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11ShaderResourceView** result, const Params& params)
{
   if (!result) return false;
   *result = nullptr;
   return Run(context, source, nullptr, result, params);
}

void ReleaseDeviceObjects(ID3D11Device* device)
{
   if (IsEnabled()) Hooks::Lifetime::RemoveState<DeviceState>(device);
}
} // namespace Luma::Effects::Bloom::D3D11
