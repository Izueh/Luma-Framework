#pragma once

#include "Engine/UE3/TemporalView.hpp"
#include "Resources/Resources.hpp"
#include "Shaders/Shaders.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include <wrl/client.h>

namespace Luma::Engine::UE3 {

// Immediate context, with compute state saved by the caller.
struct SceneMotion
{
   using Resource = Microsoft::WRL::ComPtr<ID3D11Resource>;
   using ShaderView = Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>;
   Microsoft::WRL::ComPtr<ID3D11Buffer> constants;

   struct Inputs
   {
      ShaderMatrix reprojection;
      Math::float4 rect;
      Math::float4 objects;
   };

   static_assert(sizeof(Inputs) == 96);

   static void Register()
   {
      Resources::Database::RegisterRuntimeTexture("ue3_object_velocity");
      Resources::Database::RegisterRuntimeTexture("ue3_velocity_uv");
      Resources::Database::RegisterRuntimeTexture("ue3_velocity_pixels");
      using Define = std::pair<std::string_view, std::string_view>;
      constexpr std::string_view FILE = "UE3/Luma_UE3_ObjectVelocity.hlsl";
      static constexpr Define SCREEN[] = {{"SCREEN", "1"}};
      static constexpr Define MASKED[] = {{"SCREEN", "1"}, {"MASKED", "1"}};
      static constexpr Define DGVOODOO[] = {{"SCREEN", "1"}, {"DGVOODOO", "1"}};
      constexpr Shaders::Files::CustomShader SHADERS[] = {
         {.name = "UE3_ObjectVelocity", .file = FILE, .target = "ps_5_0"},
         {.name = "UE3_ScreenVelocity", .file = FILE, .target = "ps_5_0", .defines = SCREEN},
         {.name = "UE3_MaskedScreenVelocity", .file = FILE, .target = "ps_5_0", .defines = MASKED},
         {.name = "UE3_DgVoodooScreenVelocity", .file = FILE, .target = "ps_5_0", .defines = DGVOODOO},
      };
      for (const Shaders::Files::CustomShader& shader : SHADERS)
         Shaders::Files::AddCustom(shader);
   }

   static ShaderView ReadView(ID3D11Device* device, ID3D11Resource* texture, DXGI_FORMAT format)
   {
      D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
      desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      desc.Texture2D.MipLevels = 1;
      desc.Format = format;
      ShaderView srv;
      if (texture)
         device->CreateShaderResourceView(texture, &desc, &srv);
      return srv;
   }

   bool Generate(ID3D11Device* device, ID3D11DeviceContext* context, Math::uint2 size, const Inputs& data,
      ID3D11ShaderResourceView* depth, ID3D11ShaderResourceView* objects, Math::float2 delta, ID3D11ShaderResourceView* screen_mask = nullptr)
   {
      namespace Db = Resources::Database;
      constexpr auto camera = "UE3_CameraVelocity"_h;
      constexpr auto convert = "UE3_UnjitterMVs"_h;
      constexpr UINT bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      if (!depth || !Db::HasShader(device, camera) || !Db::HasShader(device, convert))
         return false;
      auto uv = Db::GetTexture(device, "ue3_velocity_uv"_h, size.x, size.y, DXGI_FORMAT_R16G16_FLOAT, bind);
      auto pixels = Db::GetTexture(device, "ue3_velocity_pixels"_h, size.x, size.y, DXGI_FORMAT_R16G16_FLOAT, bind);
      if (!uv || !uv->srv || !uv->uav || !pixels || !pixels->uav)
         return false;
      if (!constants)
      {
         D3D11_BUFFER_DESC desc{sizeof(Inputs), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
         if (FAILED(device->CreateBuffer(&desc, nullptr, &constants)))
            return false;
      }
      context->UpdateSubresource(constants.Get(), 0, nullptr, &data, 0, 0);
      Db::BindShader(context, camera);
      context->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
      ID3D11ShaderResourceView* sources[] = {depth, objects, screen_mask};
      context->CSSetShaderResources(0, 3, sources);
      context->CSSetUnorderedAccessViews(0, 1, uv->uav.GetAddressOf(), nullptr);
      context->Dispatch((size.x + 15) / 16, (size.y + 15) / 16, 1);
      context->CSSetUnorderedAccessViews(0, 1, pixels->uav.GetAddressOf(), nullptr);
      Db::BindShader(context, convert, {.custom_data_1 = size.x, .custom_data_2 = size.y, .custom_data_3 = delta.x, .custom_data_4 = delta.y});
      context->CSSetShaderResources(0, 1, uv->srv.GetAddressOf());
      context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
      ID3D11UnorderedAccessView* empty = nullptr;
      context->CSSetUnorderedAccessViews(0, 1, &empty, nullptr);
      Db::TagResource(context, Db::Scene::MOTION_VECTORS, pixels->resource.Get());
      return true;
   }
};
} // namespace Luma::Engine::UE3
