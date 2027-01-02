#include "Shaders/D3D11/D3D11Shaders.hpp"

#include "Draw/DrawModule.hpp"
#include "Hooks/D3D11/D3D11Stages.hpp"
#include "Hooks/HookScope.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Shaders {
namespace D3D11 {
namespace {

template <typename Shader, typename Method>
ComPtr<ID3D11DeviceChild> Create(ID3D11Device* device, Method create, std::span<const uint8_t> bytecode, ID3D11ClassLinkage* linkage)
{
   ComPtr<Shader> shader;
   if (FAILED((device->*create)(bytecode.data(), bytecode.size(), linkage, &shader)))
      return nullptr;
   return shader;
}

// A bind may still be passing a replaced object to the API on another thread this many presents later, at most
constexpr uint64_t RETIRED_PRESENTS = 2;
} // namespace

ComPtr<ID3D11DeviceChild> CreateShader(ID3D11Device* device, ShaderStage stage, std::span<const uint8_t> bytecode, ID3D11ClassLinkage* linkage)
{
   Hooks::Scope::Guard scope;
   switch (stage)
   {
   case ShaderStage::Vertex: return Create<ID3D11VertexShader>(device, &ID3D11Device::CreateVertexShader, bytecode, linkage);
   case ShaderStage::Hull: return Create<ID3D11HullShader>(device, &ID3D11Device::CreateHullShader, bytecode, linkage);
   case ShaderStage::Domain: return Create<ID3D11DomainShader>(device, &ID3D11Device::CreateDomainShader, bytecode, linkage);
   case ShaderStage::Geometry: return Create<ID3D11GeometryShader>(device, &ID3D11Device::CreateGeometryShader, bytecode, linkage);
   case ShaderStage::Pixel: return Create<ID3D11PixelShader>(device, &ID3D11Device::CreatePixelShader, bytecode, linkage);
   case ShaderStage::Compute: return Create<ID3D11ComputeShader>(device, &ID3D11Device::CreateComputeShader, bytecode, linkage);
   }
   return nullptr;
}

ComPtr<ID3D11DeviceChild> GetBoundShader(ID3D11DeviceContext* context, ShaderStage stage, std::vector<ComPtr<ID3D11ClassInstance>>& instances)
{
   Hooks::Scope::Guard scope;
   const bool preserve = Draw::GetRecorded().preserve_class_instances;
   instances.clear();
   return Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() -> ComPtr<ID3D11DeviceChild> {
      using Traits = Hooks::D3D11::StageTraits<Stage>;
      ComPtr<typename Traits::Shader> shader;
      if (preserve)
      {
         ID3D11ClassInstance* raw[D3D11_SHADER_MAX_INTERFACES] = {};
         UINT count = D3D11_SHADER_MAX_INTERFACES;
         (context->*Traits::GetShader)(&shader, raw, &count);
         instances.resize(count);
         for (UINT i = 0; i < count; ++i)
            instances[i].Attach(raw[i]);
      }
      else
         (context->*Traits::GetShader)(&shader, nullptr, nullptr);
      return shader;
   });
}

void Bind(ID3D11DeviceContext* context, ShaderStage stage, ID3D11DeviceChild* shader, ID3D11ClassInstance* const* instances, UINT count)
{
   Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() {
      using Traits = Hooks::D3D11::StageTraits<Stage>;
      (context->*Traits::SetShader)(static_cast<typename Traits::Shader*>(shader), instances, count);
   });
}

bool Publish(ID3D11Device* device, ShaderStage stage, Published& published, std::shared_ptr<const CompiledShader> compiled, Retired& retired,
   ID3D11ClassLinkage* linkage)
{
   const bool same = published.compiled == compiled || (published.compiled && compiled && published.compiled->bytecode == compiled->bytecode);
   if (same)
   {
      published.compiled = std::move(compiled);
      return true;
   }
   // Refused bytecode is kept too, so it isn't tried again before it changes
   ComPtr<ID3D11DeviceChild> object = compiled ? CreateShader(device, stage, compiled->bytecode, linkage) : nullptr;
   std::unique_ptr<Live> live = object ? std::make_unique<Live>(std::move(object), compiled) : nullptr;
   published.current.store(live.get(), std::memory_order_release);
   if (published.live)
      retired.lives.emplace_back(std::move(published.live), GetFrame());
   const bool created = live || !compiled;
   published.live = std::move(live);
   published.compiled = std::move(compiled);
   return created;
}

void ReleaseRetired(Retired& retired)
{
   const uint64_t frame = GetFrame();
   std::erase_if(retired.lives, [frame](const auto& live) { return frame >= live.second + RETIRED_PRESENTS; });
}

void Release(Published& published)
{
   published.current.store(nullptr, std::memory_order_release);
   published.live.reset();
   published.compiled.reset();
}
} // namespace D3D11
} // namespace Shaders
} // namespace Luma
