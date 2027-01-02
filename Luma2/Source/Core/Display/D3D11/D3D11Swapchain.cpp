#include "Display/D3D11/D3D11Swapchain.hpp"

#include <cstdint>
#include <optional>

#include <d3d11_4.h>

#include "Display/D3D11/D3D11Composition.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Profile/D3D11GpuTime.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Hash.hpp"
#include "Log/Log.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Display {
namespace Swapchain {
namespace D3D11 {
namespace {

// The allocator's keys, one pair per composition (a device can present several swapchains)
void SetKeys(ID3D11Device* device, Composition& composition)
{
   if (composition.device)
      return;
   const uint64_t salt = uint64_t(reinterpret_cast<uintptr_t>(&composition)) * 0x9E3779B97F4A7C15ull;
   composition.device = device;
   composition.copy_key = "display_composition_source"_h ^ salt;
   composition.hudless_key = "display_composed_hudless"_h ^ salt;
}

std::optional<Resources::Allocator::D3D11::Texture> PrepareCopy(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc, Composition& composition)
{
   SetKeys(device, composition);
   return Resources::Allocator::D3D11::Acquire(device, composition.copy_key,
      {.name = "display_composition_source", .width = desc.Width, .height = desc.Height, .format = desc.Format});
}

ID3D11ShaderResourceView* GetView(ID3D11Device* device, ID3D11Resource* resource, DXGI_FORMAT format, Composition& composition)
{
   if (composition.viewed.Get() != resource || !composition.view)
   {
      composition.view.Reset();
      composition.viewed = resource;
      const D3D11_SHADER_RESOURCE_VIEW_DESC desc = {.Format = format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = {.MostDetailedMip = 0, .MipLevels = 1}};
      if (FAILED(device->CreateShaderResourceView(resource, &desc, &composition.view)))
         return nullptr;
   }
   return composition.view.Get();
}

// Without composition the real buffer still gets the game's image where it can be copied, black where it can't
void Fallback(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* source, ID3D11Texture2D* target)
{
   D3D11_TEXTURE2D_DESC source_desc;
   D3D11_TEXTURE2D_DESC target_desc;
   source->GetDesc(&source_desc);
   target->GetDesc(&target_desc);
   if (source_desc.Width == target_desc.Width && source_desc.Height == target_desc.Height && source_desc.SampleDesc.Count == target_desc.SampleDesc.Count &&
      Utils::Format::DXGI::AreCopyCompatible(source_desc.Format, target_desc.Format))
   {
      context->CopyResource(target, source);
      return;
   }
   ComPtr<ID3D11RenderTargetView> view;
   if (SUCCEEDED(device->CreateRenderTargetView(target, nullptr, &view)))
   {
      constexpr FLOAT BLACK[4] = {0.f, 0.f, 0.f, 1.f};
      context->ClearRenderTargetView(view.Get(), BLACK);
   }
}

DXGI_FORMAT GetBufferFormat(const DXGI::BufferDesc& desc)
{
   if (desc.flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE)
      return desc.format;
   switch (desc.format)
   {
   case DXGI_FORMAT_R8G8B8A8_UNORM:
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return Utils::Format::DXGI::GetTypeless(desc.format);
   default: return desc.format;
   }
}
} // namespace

ComPtr<ID3D11Texture2D> CreateBuffer(ID3D11Device* device, const DXGI::BufferDesc& desc)
{
   D3D11_TEXTURE2D_DESC1 texture_desc = {
      .Width = desc.width,
      .Height = desc.height,
      .MipLevels = 1,
      .ArraySize = 1,
      .Format = desc.format,
      .SampleDesc = {desc.sample_count, 0},
      .Usage = D3D11_USAGE_DEFAULT,
      .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
   };
   if ((desc.usage & DXGI_USAGE_UNORDERED_ACCESS) && desc.sample_count <= 1)
      texture_desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
   if (desc.flags & DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE)
      texture_desc.MiscFlags |= D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
   const DXGI_FORMAT buffer_format = GetBufferFormat(desc);
   const D3D11_TEXTURE2D_DESC plain_desc = {texture_desc.Width, texture_desc.Height, texture_desc.MipLevels, texture_desc.ArraySize, buffer_format,
      texture_desc.SampleDesc, texture_desc.Usage, texture_desc.BindFlags, texture_desc.CPUAccessFlags, texture_desc.MiscFlags};
   ComPtr<ID3D11Texture2D> texture;
   if (FAILED(device->CreateTexture2D(&plain_desc, nullptr, &texture)))
   {
      Log::Error("Swapchain: the game's D3D11 back buffer couldn't be created ({}x{}, format {})", desc.width, desc.height, uint32_t(desc.format));
      return nullptr;
   }
   texture->SetPrivateData(WKPDID_D3DDebugObjectName, sizeof("Luma game back buffer") - 1, "Luma game back buffer");
   if (buffer_format != desc.format)
      Hooks::Lifetime::SetState<DXGI_FORMAT>(texture.Get(), desc.format);
   if (Resources::Mirrors::IsNeeded())
      Resources::Mirrors::D3D11::UpgradeTexture(device, texture_desc, nullptr, texture.Get());
   return texture;
}

void AttachInPlaceBuffer(IDXGISwapChain* swapchain, DXGI_FORMAT game_format)
{
   ComPtr<ID3D11Texture2D> buffer;
   if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer))))
   {
      Log::Warning("Swapchain: the in place buffer of {} wasn't found, its views take the real format", static_cast<void*>(swapchain));
      return;
   }
   D3D11_TEXTURE2D_DESC desc;
   buffer->GetDesc(&desc);
   if (Utils::Format::DXGI::GetTypeless(desc.Format) == Utils::Format::DXGI::GetTypeless(game_format))
      return;
   const Resources::Upgrade::TextureInfo real = {
      .width = desc.Width,
      .height = desc.Height,
      .samples = desc.SampleDesc.Count,
      .format = desc.Format,
   };
   Resources::Upgrade::TextureInfo original = real;
   original.format = game_format;
   Resources::Mirrors::AttachInPlace(buffer.Get(), original, real);
}

bool Compose(IDXGISwapChain* swapchain, ID3D11Device* device, ID3D11Texture2D* game_buffer, Composition& composition, const Display::Composition::Pass& pass)
{
   ComPtr<ID3D11Texture2D> target;
   if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&target))))
      return false;
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(&context);

   ID3D11Texture2D* source = game_buffer ? game_buffer : target.Get();
   // The upgraded mirror holds what the game drew while it's swapped in
   if (game_buffer && Resources::Mirrors::IsSwapping())
   {
      ComPtr<ID3D11Texture2D> mirror;
      if (ID3D11Resource* resource = Resources::Mirrors::FindMirror(game_buffer); resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&mirror))))
         source = mirror.Get();
   }
   D3D11_TEXTURE2D_DESC source_desc;
   source->GetDesc(&source_desc);
   if (const DXGI_FORMAT format = Resources::Mirrors::FindBufferFormat(source); format != DXGI_FORMAT_UNKNOWN)
      source_desc.Format = format;
   ID3D11ShaderResourceView* view = nullptr;
   // In place reads a copy of what it writes; a multisampled image is resolved first
   if (!game_buffer || source_desc.SampleDesc.Count > 1)
   {
      const std::optional<Resources::Allocator::D3D11::Texture> copy = PrepareCopy(device, source_desc, composition);
      if (!copy)
         return false;
      if (source_desc.SampleDesc.Count > 1)
         context->ResolveSubresource(copy->resource, 0, source, 0, source_desc.Format);
      else
         context->CopyResource(copy->resource, source);
      view = copy->srv;
   }
   else
      view = GetView(device, source, source_desc.Format, composition);
   if (game_buffer)
      Profile::GpuTime::D3D11::SkipBackBufferWait(device, context.Get(), target.Get());
   if (view && Display::Composition::D3D11::Compose(context.Get(), view, target.Get(), pass))
      return true;
   if (game_buffer)
      Fallback(device, context.Get(), source, target.Get());
   return false;
}

ID3D11Texture2D* ComposeHudless(IDXGISwapChain* swapchain, ID3D11Device* device, UINT game_width, UINT game_height, Composition& composition,
   const Display::Composition::Pass& pass)
{
   ComPtr<ID3D11Texture2D> source;
   const Resources::Database::D3D11::EntryResource found = Resources::Database::FindResource(device, Resources::Database::Fg::HUDLESS);
   ID3D11Resource* const tagged = found.tagged ? found.resource.Get() : nullptr;
   if (!tagged || FAILED(tagged->QueryInterface(IID_PPV_ARGS(&source))))
      return nullptr;
   D3D11_TEXTURE2D_DESC source_desc;
   source->GetDesc(&source_desc);
   if (source_desc.Width != game_width || source_desc.Height != game_height || source_desc.SampleDesc.Count != 1)
      return nullptr;
   ComPtr<ID3D11Texture2D> real;
   if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&real))))
      return nullptr;
   D3D11_TEXTURE2D_DESC real_desc;
   real->GetDesc(&real_desc);
   SetKeys(device, composition);
   const std::optional<Resources::Allocator::D3D11::Texture> target = Resources::Allocator::D3D11::Acquire(device, composition.hudless_key,
      {.name = "fg_composed_hudless",
         .width = real_desc.Width,
         .height = real_desc.Height,
         .format = real_desc.Format,
         .usage = Resources::Allocator::Usage::ShaderRead | Resources::Allocator::Usage::RenderTarget});
   if (!target)
      return nullptr;
   if (composition.hudless_viewed.Get() != source.Get() || !composition.hudless_view)
   {
      composition.hudless_view.Reset();
      composition.hudless_viewed = source;
      const DXGI_FORMAT format = Resources::Mirrors::FindBufferFormat(source.Get());
      const D3D11_SHADER_RESOURCE_VIEW_DESC desc = {.Format = format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = {.MostDetailedMip = 0, .MipLevels = 1}};
      if (FAILED(device->CreateShaderResourceView(source.Get(), format != DXGI_FORMAT_UNKNOWN ? &desc : nullptr, &composition.hudless_view)))
         return nullptr;
   }
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(&context);
   if (!Display::Composition::D3D11::Compose(context.Get(), composition.hudless_view.Get(), target->resource, pass))
      return nullptr;
   return target->resource;
}

Composition::~Composition()
{
   if (!device)
      return;
   Resources::Allocator::D3D11::Release(device, copy_key);
   Resources::Allocator::D3D11::Release(device, hudless_key);
}

void PrepareResize(ID3D11Device* device, Composition& composition)
{
   composition.view.Reset();
   composition.viewed.Reset();
   composition.hudless_view.Reset();
   composition.hudless_viewed.Reset();
   // D3D11 releases what the context used later: a resize fails while it holds a view of a real buffer
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(&context);
   context->Flush();
}
} // namespace D3D11
} // namespace Swapchain
} // namespace Display
} // namespace Luma
