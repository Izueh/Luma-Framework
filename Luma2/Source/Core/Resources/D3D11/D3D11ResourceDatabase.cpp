#include "Resources/D3D11/D3D11ResourceDatabase.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <deque>
#include <optional>
#include <span>
#include <vector>

#include <wrl/client.h>

#include <DDSTextureLoader11.h>

#include "Settings/SettingsRegistry.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Game/D3D11/D3D11DrawEvents.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/D3D11/D3D11Stages.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceTagPolicy.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/TextureLoader.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Hooks/HookScope.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Debug.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Database {
namespace {

struct RuntimeSlot
{
   ComPtr<ID3D11Resource> tagged; // Cleared at present.
   ComPtr<ID3D11ShaderResourceView> tagged_srv;
   TagPolicy policy;

   uint64_t GetOwnKey(uint64_t name_hash) const { return policy.SelectedOwnKey(name_hash); }

   bool HasOwn() const { return policy.HasOwn(); }
};

struct DeviceEntryObjects
{
   Shaders::D3D11::Published shader;
   ComPtr<ID3D11Buffer> buffer;
   ComPtr<ID3D11ShaderResourceView> view; // Textures
   RuntimeSlot runtime; // RuntimeTexture
};

// In the device's private data. Its objects hold the device: they're released when the game releases it.
struct DeviceResources
{
   // Null for a device created inside Luma's scope: Luma's shaders aren't made on it
   std::shared_ptr<Shaders::Store> shader_store;
   // Only late shaders need storage beyond the immutable device arrays.
   std::deque<Shaders::D3D11::Published> late_shaders;
   uint32_t count = 0;
   std::unique_ptr<DeviceEntryObjects[]> objects;
   std::array<ComPtr<ID3D11SamplerState>, Bindings::STATIC_SAMPLER_COUNT> samplers;
   // Lock order: before Database's publication lock (GetShader). Mutable: binding a runtime texture reads it.
   mutable std::mutex mutex;
   Shaders::D3D11::Retired retired;
   uint64_t generation = UINT64_MAX; // Of the publication applied
   bool released = false;
};

struct ContextUploadState
{
   const DeviceResources* device_resources = nullptr;
   WriteTarget target;
   std::vector<Upload> uploads; // Per entry
   std::vector<std::byte> written; // Scratch for writing an entry before uploading it
};

D3D11_SAMPLER_DESC MakeSamplerDesc(Bindings::StaticSampler sampler)
{
   D3D11_SAMPLER_DESC desc = {};
   desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
   desc.MaxLOD = D3D11_FLOAT32_MAX;
   desc.MaxAnisotropy = 1;
   switch (sampler)
   {
   case Bindings::StaticSampler::PointClamp:
      desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      break;
   case Bindings::StaticSampler::LinearClamp:
      desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      break;
   case Bindings::StaticSampler::LinearWrap:
      desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
      break;
   case Bindings::StaticSampler::AnisotropicWrap:
      desc.Filter = D3D11_FILTER_ANISOTROPIC;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
      desc.MaxAnisotropy = 16;
      break;
   case Bindings::StaticSampler::PointWrap:
      desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
      break;
   }
   return desc;
}

ComPtr<ID3D11Buffer> CreateBuffer(ID3D11Device* device, const Entry& entry)
{
   const D3D11_BUFFER_DESC desc = {entry.size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
   ComPtr<ID3D11Buffer> buffer;
   if (FAILED(device->CreateBuffer(&desc, nullptr, &buffer)))
      Log::Error("Resources: \"{}\" ({} bytes) couldn't be created", entry.name, entry.size);
   return buffer;
}

// A .dds file as a texture and its view. In the device's creation: the files are few and small (a noise texture), read once per device.
ComPtr<ID3D11ShaderResourceView> LoadTexture(ID3D11Device* device, uint32_t index)
{
   const Entry& entry = Get(index);
   const std::filesystem::path path = Textures::Find(index);
   ComPtr<ID3D11ShaderResourceView> view;
   const HRESULT result = path.empty() ? HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) : DirectX::CreateDDSTextureFromFile(device, path.c_str(), nullptr, &view);
   if (FAILED(result))
      Log::Error("Resources: texture \"{}\" ({}) couldn't be loaded (0x{:08X})", entry.name, entry.file, uint32_t(result));
   return view;
}

// With the device resources locked
void UpdateShaders(ID3D11Device* device, DeviceResources& device_resources)
{
   if (!device_resources.shader_store)
      return;
   const uint64_t generation = GetGeneration(*device_resources.shader_store);
   if (device_resources.generation == generation)
      return;
   device_resources.generation = generation;
   const uint32_t count = GetCount();
   device_resources.late_shaders.resize(count - device_resources.count);
   for (uint32_t index = 0; index < count; index++)
   {
      const Entry& entry = Get(index);
      if (entry.kind == Kind::Shader &&
         !Shaders::D3D11::Publish(device, entry.stage, index < device_resources.count ? device_resources.objects[index].shader : device_resources.late_shaders[index - device_resources.count], Database::GetShader(*device_resources.shader_store, index).compiled,
            device_resources.retired, nullptr))
         Log::Error("Resources: the device refused shader \"{}\"", entry.name);
   }
}

const DeviceResources* GetDeviceResources(ID3D11DeviceContext* context, ContextUploadState& upload_state)
{
   if (!upload_state.device_resources)
   {
      ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      // The device's other states are created with it, before its resources
      upload_state.device_resources = Hooks::Lifetime::GetState<DeviceResources>(device.Get());
      if (upload_state.device_resources)
         upload_state.target = {device.Get(), Devices::Find(device.Get())};
   }
   return upload_state.device_resources;
}

template <typename Write>
bool WriteBuffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer, uint32_t size, Write&& write)
{
   D3D11_MAPPED_SUBRESOURCE mapped = {};
   if (FAILED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return false;
   write(std::span(static_cast<std::byte*>(mapped.pData), size));
   context->Unmap(buffer, 0);
   return true;
}

#if DEVELOPMENT && defined(_DEBUG)
// The slot holds nothing or the entry's own buffer, otherwise Luma takes a slot the game uses
void CheckSlot(ID3D11DeviceContext* context, ShaderStage stage, uint32_t slot, ID3D11Buffer* buffer)
{
   ComPtr<ID3D11Buffer> bound;
   Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() { (context->*Hooks::D3D11::StageTraits<Stage>::GetConstantBuffers)(slot, 1, &bound); });
   ASSERT_ONCE_MSG(!bound || bound.Get() == buffer, "The game has a cbuffer bound at a slot Luma binds its own to");
}
#endif

ID3D11Resource* ResolveActiveResource(ID3D11Resource* resource)
{
   if (!resource)
      return nullptr;
   if (Mirrors::IsSwapping())
   {
      if (ID3D11Resource* mirror = Mirrors::FindMirror(resource))
         return mirror;
   }
   return resource;
}

ComPtr<ID3D11Texture2D> CopyResourceIntoSlot(ID3D11DeviceContext* context, ID3D11Resource* source, uint64_t name_hash, DXGI_FORMAT format_override, UINT extra_bind_flags, bool snapshot = false)
{
   if (!context || !source)
      return nullptr;
   ComPtr<ID3D11Texture2D> source_texture;
   if (FAILED(source->QueryInterface(IID_PPV_ARGS(source_texture.GetAddressOf()))))
   {
      LUMA_UNIMPLEMENTED("a copy of a resource that isn't a 2D texture (a buffer) into a runtime texture");
      return nullptr;
   }
   D3D11_TEXTURE2D_DESC desc = {};
   source_texture->GetDesc(&desc);
   if (desc.SampleDesc.Count != 1)
   {
      LUMA_UNIMPLEMENTED("a copy of a texture with samples into a runtime texture");
      return nullptr;
   }
   DXGI_FORMAT format = format_override;
   if (format == DXGI_FORMAT_UNKNOWN)
      format = Mirrors::FindBufferFormat(source);
   if (format == DXGI_FORMAT_UNKNOWN)
      format = desc.Format;
   // A depth format can't be a shader resource: its family's typeless one, which copies the same
   if (Utils::Format::DXGI::IsDepthStencil(format) && !Utils::Format::DXGI::IsTypeless(format))
      format = Utils::Format::DXGI::GetTypeless(format);
   const UINT bind_flags = D3D11_BIND_SHADER_RESOURCE | extra_bind_flags;
   ComPtr<ID3D11Device> device;
   context->GetDevice(device.GetAddressOf());
   ComPtr<ID3D11Texture2D> managed;
   if (snapshot)
   {
      DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device.Get());
      const auto index = Find(name_hash);
      if (!device_resources || !index)
         return nullptr;
      std::scoped_lock lock(device_resources->mutex);
      if (device_resources->released)
         return nullptr;
      const Entry& entry = Get(*index);
      const auto copy = Allocator::D3D11::Acquire(device.Get(), CopyKey(name_hash),
         {.name = entry.name, .width = desc.Width, .height = desc.Height, .format = format, .usage = Allocator::Usage::ShaderRead, .invalidation = entry.invalidation & Invalidation::SwapchainResize});
      managed = copy ? copy->resource : nullptr;
   }
   else if (const std::optional<D3D11::Texture> texture = GetTexture(device.Get(), name_hash, desc.Width, desc.Height, format, bind_flags))
      managed = texture->resource;
   if (!managed)
      return nullptr;
   Hooks::Scope::Guard scope;
   // The top mip of the first slice: Luma's texture has one
   if (desc.MipLevels == 1 && desc.ArraySize == 1)
      context->CopyResource(managed.Get(), source);
   else
      context->CopySubresourceRegion(managed.Get(), 0, 0, 0, 0, source, 0, nullptr);
   return managed;
}

// With the device resources locked: the references are taken before another thread can drop the texture
D3D11::Texture ToTexture(const Allocator::D3D11::Texture& texture)
{
   return {.resource = texture.resource, .srv = texture.srv, .rtv = texture.rtv, .uav = texture.uav, .dsv = texture.dsv, .created = texture.created};
}

bool BindAvailableRequests(ID3D11DeviceContext* context, ContextUploadState& upload_state, const DeviceResources& device_resources, ShaderStage stage,
   std::span<const Shaders::Request> requests, const CustomData& custom)
{
   upload_state.uploads.resize(device_resources.count);
   bool bound = false;
   for (const Shaders::Request& request : requests)
   {
      if (request.entry >= device_resources.count)
         continue;
      const Entry& entry = Get(request.entry);
      if (IsTexture(entry.kind))
      {
         ComPtr<ID3D11ShaderResourceView> view;
         if (entry.kind == Kind::RuntimeTexture)
         {
            std::scoped_lock lock(device_resources.mutex);
            const RuntimeSlot& runtime = device_resources.objects[request.entry].runtime;
            if (runtime.HasOwn())
            {
               if (const auto texture = Allocator::D3D11::Find(std::get<ID3D11Device*>(upload_state.target.device), runtime.GetOwnKey(entry.name_hash)))
                  view = texture->srv;
            }
            // A reference-only entry can have an eligible key but no allocated texture.
            if (!view)
               view = runtime.tagged_srv;
         }
         else
            view = device_resources.objects[request.entry].view;
         ID3D11ShaderResourceView* const raw = view.Get();
         Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() { (context->*Hooks::D3D11::StageTraits<Stage>::SetShaderResources)(request.slot, 1, &raw); });
         bound = bound || raw != nullptr;
         continue;
      }
      ID3D11Buffer* buffer = device_resources.objects[request.entry].buffer.Get();
      if (entry.kind != Kind::ConstantBuffer || !buffer)
         continue;
      upload_state.target.position_scale = Mirrors::D3D11::GetPositionScale(context);
      UploadIfDirty(entry, upload_state.uploads[request.entry], upload_state.written, custom, upload_state.target,
         [&](auto&& write) { return WriteBuffer(context, buffer, entry.size, write); });
#if DEVELOPMENT && defined(_DEBUG)
      // With the game's buffers restored after the draw, Luma's in a slot of the game's is expected
      if (!LumaCBuffers::GetOptions().restore_after_draw)
         CheckSlot(context, stage, request.slot, buffer);
#endif
      Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() { (context->*Hooks::D3D11::StageTraits<Stage>::SetConstantBuffers)(request.slot, 1, &buffer); });
      bound = true;
   }
   return bound;
}

} // namespace

void CreateDeviceObjects(ID3D11Device* device)
{
   DeviceResources* device_resources = Hooks::Lifetime::SetState<DeviceResources>(device);
   if (!device_resources)
      return;
   std::scoped_lock lock(device_resources->mutex);
   device_resources->shader_store = Shaders::GetStore(device);
   device_resources->count = GetCount();
   device_resources->objects = std::make_unique<DeviceEntryObjects[]>(device_resources->count);
   for (uint32_t index = 0; index < device_resources->count; index++)
   {
      if (const Entry& entry = Get(index); entry.kind == Kind::ConstantBuffer)
         device_resources->objects[index].buffer = CreateBuffer(device, entry);
      else if (entry.kind == Kind::Texture)
         device_resources->objects[index].view = LoadTexture(device, index);
   }
   UpdateShaders(device, *device_resources);
}

void D3D11::UpdateShaderObjects(ID3D11Device* device)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   if (!device_resources)
      return;
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return;
   Shaders::D3D11::ReleaseRetired(device_resources->retired);
   UpdateShaders(device, *device_resources);
}

void ReleaseDeviceObjects(ID3D11Device* device)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   if (!device_resources)
      return;
   std::scoped_lock lock(device_resources->mutex);
   for (uint32_t index = 0; index < device_resources->count; index++)
   {
      Shaders::D3D11::Release(device_resources->objects[index].shader);
      device_resources->objects[index].buffer.Reset();
      device_resources->objects[index].view.Reset();
      device_resources->objects[index].runtime = {};
   }
   for (auto& shader : device_resources->late_shaders)
      Shaders::D3D11::Release(shader);
   device_resources->retired.lives.clear();
   device_resources->samplers = {};
   device_resources->shader_store.reset();
   device_resources->released = true;
}

ID3D11SamplerState* GetSampler(ID3D11Device* device, Bindings::StaticSampler sampler)
{
   const uint32_t index = uint32_t(sampler);
   if (!device || index >= Bindings::STATIC_SAMPLER_COUNT)
      return nullptr;
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   if (!device_resources)
      return nullptr;
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return nullptr;
   if (!device_resources->samplers[index])
   {
      const D3D11_SAMPLER_DESC desc = MakeSamplerDesc(sampler);
      Hooks::Scope::Guard scope;
      device->CreateSamplerState(&desc, &device_resources->samplers[index]);
   }
   return device_resources->samplers[index].Get();
}

const Shaders::D3D11::Live* D3D11::GetShader(ID3D11Device* device, uint64_t name_hash)
{
   const DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index)
      return nullptr;
   if (*index >= device_resources->count)
   {
      std::scoped_lock lock(device_resources->mutex);
      const auto late = *index - device_resources->count;
      return late < device_resources->late_shaders.size() ? device_resources->late_shaders[late].current.load(std::memory_order_acquire) : nullptr;
   }
   return device_resources->objects[*index].shader.current.load(std::memory_order_acquire);
}

bool HasShader(ID3D11Device* device, uint64_t name_hash)
{
   const Shaders::D3D11::Live* shader = D3D11::GetShader(device, name_hash);
   return shader && shader->object;
}

void BindShader(ID3D11DeviceContext* context, uint64_t name_hash, const CustomData& custom)
{
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   const Shaders::D3D11::Live* shader = D3D11::GetShader(device.Get(), name_hash);
   const std::optional<uint32_t> entry = Find(name_hash);
   if (!shader || !entry)
      return;
   const ShaderStage stage = Get(*entry).stage;
   Shaders::D3D11::Bind(context, stage, shader->object.Get());
   // From a draw event, the handler restores the game's buffers after the call and binds no other requests
   if (D3D11::BindRequested(context, stage, *shader->compiled, custom))
      Game::DrawEvents::D3D11::RecordLumaStage(context, stage);
}

static void TagActiveResource(ID3D11DeviceContext* context, uint64_t name_hash, ID3D11Resource* resource, Tag tag, ID3D11ShaderResourceView* srv)
{
   if (!context || !resource)
      return;
   ComPtr<ID3D11Device> device;
   context->GetDevice(device.GetAddressOf());
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device.Get());
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->count)
      return;
   if (tag == Tag::Copy)
   {
      const bool copied = IsRead(Get(*index)) && CopyResourceIntoSlot(context, resource, name_hash, DXGI_FORMAT_UNKNOWN, 0, true);
      std::scoped_lock lock(device_resources->mutex);
      if (device_resources->released)
         return;
      RuntimeSlot& slot = device_resources->objects[*index].runtime;
      slot.tagged.Reset();
      slot.tagged_srv.Reset();
      slot.policy.OnCopy(copied);
      return;
   }
   std::scoped_lock lock(device_resources->mutex);
   if (!device_resources->released)
   {
      RuntimeSlot& slot = device_resources->objects[*index].runtime;
      slot.tagged = resource;
      slot.tagged_srv = srv;
      slot.policy.OnReference();
   }
}

void TagResource(ID3D11DeviceContext* context, uint64_t name_hash, ID3D11Resource* resource, Tag tag)
{
   TagActiveResource(context, name_hash, ResolveActiveResource(resource), tag, nullptr);
}

void TagResource(ID3D11DeviceContext* context, uint64_t name_hash, Tag tag)
{
   if (!context)
      return;
   ComPtr<ID3D11Device> device;
   context->GetDevice(device.GetAddressOf());
   if (const auto texture = FindTexture(device.Get(), name_hash))
      TagResource(context, name_hash, texture->resource.Get(), tag);
}

ID3D11Resource* TagBoundSRV(ID3D11DeviceContext* context, ShaderStage stage, UINT slot, uint64_t name_hash, Tag tag)
{
   if (!context)
      return nullptr;
   ComPtr<ID3D11ShaderResourceView> srv;
   Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() { (context->*Hooks::D3D11::StageTraits<Stage>::GetShaderResources)(slot, 1, srv.GetAddressOf()); });
   if (!srv)
      return nullptr;
   ComPtr<ID3D11Resource> resource;
   srv->GetResource(resource.GetAddressOf());
   ID3D11Resource* active = ResolveActiveResource(resource.Get());
   // Preserve the game's view range and format, using the corresponding upgraded view when needed.
   if (tag != Tag::Copy && active != resource.Get())
      srv = Mirrors::D3D11::FindMirrorView(srv.Get());
   TagActiveResource(context, name_hash, active, tag, srv.Get());
   return active;
}

ID3D11Resource* TagBoundRTV(ID3D11DeviceContext* context, UINT slot, uint64_t name_hash, Tag tag)
{
   if (!context || slot >= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
      return nullptr;
   ComPtr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
   context->OMGetRenderTargets(slot + 1, rtvs[0].GetAddressOf(), nullptr);
   if (!rtvs[slot])
      return nullptr;
   ComPtr<ID3D11Resource> resource;
   rtvs[slot]->GetResource(resource.GetAddressOf());
   TagResource(context, name_hash, resource.Get(), tag);
   return ResolveActiveResource(resource.Get());
}

ID3D11Resource* TagBoundDSV(ID3D11DeviceContext* context, uint64_t name_hash, Tag tag)
{
   if (!context)
      return nullptr;
   ComPtr<ID3D11DepthStencilView> dsv;
   context->OMGetRenderTargets(0, nullptr, dsv.GetAddressOf());
   if (!dsv)
      return nullptr;
   ComPtr<ID3D11Resource> resource;
   dsv->GetResource(resource.GetAddressOf());
   TagResource(context, name_hash, resource.Get(), tag);
   return ResolveActiveResource(resource.Get());
}

ID3D11Resource* D3D11::TagBoundUAV(ID3D11DeviceContext* context, UINT slot, uint64_t name_hash, Tag tag)
{
   if (!context)
      return nullptr;
   ComPtr<ID3D11UnorderedAccessView> uav;
   context->CSGetUnorderedAccessViews(slot, 1, uav.GetAddressOf());
   if (!uav)
      return nullptr;
   ComPtr<ID3D11Resource> resource;
   uav->GetResource(resource.GetAddressOf());
   TagResource(context, name_hash, resource.Get(), tag);
   return ResolveActiveResource(resource.Get());
}

ComPtr<ID3D11Texture2D> D3D11::CopyBoundSRV(ID3D11DeviceContext* context, ShaderStage stage, UINT slot, uint64_t name_hash, DXGI_FORMAT format_override, UINT extra_bind_flags)
{
   if (!context)
      return nullptr;
   ComPtr<ID3D11ShaderResourceView> srv;
   Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() { (context->*Hooks::D3D11::StageTraits<Stage>::GetShaderResources)(slot, 1, srv.GetAddressOf()); });
   if (!srv)
      return nullptr;
   ComPtr<ID3D11Resource> resource;
   srv->GetResource(resource.GetAddressOf());
   return CopyResourceIntoSlot(context, ResolveActiveResource(resource.Get()), name_hash, format_override, extra_bind_flags);
}

ComPtr<ID3D11Texture2D> D3D11::CopyBoundRTV(ID3D11DeviceContext* context, UINT slot, uint64_t name_hash, DXGI_FORMAT format_override, UINT extra_bind_flags)
{
   if (!context || slot >= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
      return nullptr;
   ComPtr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
   context->OMGetRenderTargets(slot + 1, rtvs[0].GetAddressOf(), nullptr);
   if (!rtvs[slot])
      return nullptr;
   ComPtr<ID3D11Resource> resource;
   rtvs[slot]->GetResource(resource.GetAddressOf());
   return CopyResourceIntoSlot(context, ResolveActiveResource(resource.Get()), name_hash, format_override, extra_bind_flags);
}

std::optional<D3D11::Texture> GetTexture(ID3D11Device* device, uint64_t name_hash, UINT width, UINT height, DXGI_FORMAT format, UINT bind_flags)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->count || width == 0 || height == 0 || format == DXGI_FORMAT_UNKNOWN)
      return std::nullopt;
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return std::nullopt;
   Allocator::Usage usage = Allocator::Usage::None;
   if (bind_flags & D3D11_BIND_SHADER_RESOURCE)
      usage = usage | Allocator::Usage::ShaderRead;
   if (bind_flags & D3D11_BIND_RENDER_TARGET)
      usage = usage | Allocator::Usage::RenderTarget;
   if (bind_flags & D3D11_BIND_UNORDERED_ACCESS)
      usage = usage | Allocator::Usage::UnorderedAccess;
   if (bind_flags & D3D11_BIND_DEPTH_STENCIL)
      usage = usage | Allocator::Usage::DepthStencil;
   const Entry& entry = Get(*index);
   const std::optional<Allocator::D3D11::Texture> texture = Allocator::D3D11::Acquire(device, name_hash,
      {.name = entry.name, .width = width, .height = height, .format = format, .usage = usage, .invalidation = entry.invalidation});
   if (!texture)
      return std::nullopt;
   device_resources->objects[*index].runtime.tagged.Reset();
   device_resources->objects[*index].runtime.tagged_srv.Reset();
   device_resources->objects[*index].runtime.policy.OnManagedAcquired();
   return ToTexture(*texture);
}

std::optional<D3D11::Texture> FindTexture(ID3D11Device* device, uint64_t name_hash)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->count)
      return std::nullopt;
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return std::nullopt;
   if (Get(*index).kind == Kind::Texture)
   {
      // Loaded with the device and kept until it's released
      ID3D11ShaderResourceView* const view = device_resources->objects[*index].view.Get();
      if (!view)
         return std::nullopt;
      ComPtr<ID3D11Resource> resource;
      view->GetResource(resource.GetAddressOf());
      ComPtr<ID3D11Texture2D> texture;
      resource->QueryInterface(IID_PPV_ARGS(texture.GetAddressOf()));
      return D3D11::Texture{.resource = texture, .srv = view};
   }
   const std::optional<Allocator::D3D11::Texture> texture = Allocator::D3D11::Find(device, name_hash);
   return texture ? std::optional(ToTexture(*texture)) : std::nullopt;
}

D3D11::EntryResource FindResource(ID3D11Device* device, uint64_t name_hash)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   const std::optional<uint32_t> index = Find(name_hash);
   if (!device_resources || !index || *index >= device_resources->count)
      return {};
   std::scoped_lock lock(device_resources->mutex);
   if (device_resources->released)
      return {};
   const RuntimeSlot& slot = device_resources->objects[*index].runtime;
   const std::optional<Allocator::D3D11::Texture> own = Allocator::D3D11::Find(device, name_hash);
   if (slot.tagged)
      return {.resource = slot.tagged, .tagged = true, .reference = !own || own->resource != slot.tagged.Get()};
   if (slot.policy.IsCopySelected())
   {
      const std::optional<Allocator::D3D11::Texture> copy = slot.policy.HasOwn() ? Allocator::D3D11::Find(device, CopyKey(name_hash)) : std::nullopt;
      return copy ? D3D11::EntryResource{.resource = copy->resource, .tagged = true} : D3D11::EntryResource{};
   }
   if (own)
      return {.resource = own->resource};
   // A Textures-folder file
   if (ID3D11ShaderResourceView* const view = device_resources->objects[*index].view.Get())
   {
      ComPtr<ID3D11Resource> resource;
      view->GetResource(resource.GetAddressOf());
      return {.resource = resource};
   }
   return {};
}

void ClearFrameTags(ID3D11Device* device)
{
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   if (!device_resources)
      return;
   std::scoped_lock lock(device_resources->mutex);
   for (uint32_t index = 0; index < device_resources->count; index++)
   {
      device_resources->objects[index].runtime.tagged.Reset();
      device_resources->objects[index].runtime.tagged_srv.Reset();
      device_resources->objects[index].runtime.policy.ClearFrame();
   }
}

void Invalidate(ID3D11Device* device, Invalidation reason)
{
   if (reason == Invalidation::None)
      return;
   DeviceResources* device_resources = Hooks::Lifetime::GetState<DeviceResources>(device);
   if (!device_resources)
   {
      Allocator::D3D11::Invalidate(device, reason);
      return;
   }
   // Under the lock: a bind reads an entry's view from the allocator under it
   std::scoped_lock lock(device_resources->mutex);
   // Luma's textures, every module's, the database's entries among them (their description carries the entry's invalidation)
   Allocator::D3D11::Invalidate(device, reason);
   for (uint32_t index = 0; index < device_resources->count; index++)
   {
      if (Get(index).kind == Kind::RuntimeTexture && HasInvalidation(Get(index).invalidation, reason))
         device_resources->objects[index].runtime = {};
   }
}

std::expected<bool, D3D11::BindError> D3D11::BindPatchRequests(ID3D11DeviceContext* context, ShaderStage stage, const Shaders::CompiledShader& compiled)
{
   if (compiled.requests.empty())
      return false;
   ContextUploadState* upload_state = Hooks::Lifetime::GetOrCreateStateCached<ContextUploadState>(context);
   const DeviceResources* device_resources = upload_state ? GetDeviceResources(context, *upload_state) : nullptr;
   if (!device_resources)
      return std::unexpected(BindError::MissingResource);
   for (const Shaders::Request& request : compiled.requests)
   {
      if (request.entry >= device_resources->count)
         return std::unexpected(BindError::MissingResource);
      const DeviceEntryObjects& object = device_resources->objects[request.entry];
      const Kind kind = Get(request.entry).kind;
      // A runtime texture may not exist yet: the shader reads zero until it does
      if ((kind != Kind::ConstantBuffer || !object.buffer) && (kind != Kind::Texture || !object.view) && kind != Kind::RuntimeTexture)
         return std::unexpected(BindError::MissingResource);
   }
   return Settings::IsEnabled() && BindAvailableRequests(context, *upload_state, *device_resources, stage, compiled.requests, {});
}

bool D3D11::BindRequested(ID3D11DeviceContext* context, ShaderStage stage, const Shaders::CompiledShader& compiled, const CustomData& custom, bool while_off)
{
   if (compiled.requests.empty() || (!Settings::IsEnabled() && !while_off))
      return false;
   ContextUploadState* upload_state = Hooks::Lifetime::GetOrCreateStateCached<ContextUploadState>(context);
   const DeviceResources* device_resources = upload_state ? GetDeviceResources(context, *upload_state) : nullptr;
   return device_resources && BindAvailableRequests(context, *upload_state, *device_resources, stage, compiled.requests, custom);
}

#if DEVELOPMENT
std::span<const std::byte> D3D11::GetBoundCbuffer(ID3D11DeviceContext* context, ShaderStage stage, uint32_t slot, uint32_t entry)
{
   const ContextUploadState* upload_state = Hooks::Lifetime::GetState<ContextUploadState>(context);
   if (!upload_state || !upload_state->device_resources || entry >= upload_state->uploads.size() || !upload_state->uploads[entry].done)
      return {};
   ComPtr<ID3D11Buffer> bound;
   Hooks::D3D11::WithStage(stage, [&]<ShaderStage Stage>() { (context->*Hooks::D3D11::StageTraits<Stage>::GetConstantBuffers)(slot, 1, &bound); });
   return bound && bound.Get() == upload_state->device_resources->objects[entry].buffer.Get() ? std::span(upload_state->uploads[entry].bytes) : std::span<const std::byte>();
}
#endif

void D3D11::ForgetUploads(ID3D11DeviceContext* context)
{
   if (ContextUploadState* upload_state = Hooks::Lifetime::GetOrCreateStateCached<ContextUploadState>(context))
   {
      for (Upload& upload : upload_state->uploads)
         upload.done = false;
   }
}
} // namespace Database
} // namespace Resources
} // namespace Luma
