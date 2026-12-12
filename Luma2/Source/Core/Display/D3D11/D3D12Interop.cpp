#include "Display/D3D11/D3D12Interop.hpp"

#include <algorithm>
#include <format>

#include "Draw/D3D11/D3D11Draw.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Hash.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Display {
namespace D3D11 {
namespace D3D12Interop {
namespace {
constexpr ULONGLONG FENCE_TIMEOUT_MS = 2000;
constexpr uint64_t COPY_DEPTH_CS_HASH = "Luma_CopyDepth_CS"_h;

void LogError(Context& context, const std::string& message)
{
   if (context.logged_errors++ < 10)
      Log::Error("D3D12Interop: {}", message);
}

bool WaitForFence(Context& context, UINT64 value)
{
   if (!context.fence_12 || value == 0)
      return true;
   const ULONGLONG deadline = GetTickCount64() + FENCE_TIMEOUT_MS;
   while (context.fence_12->GetCompletedValue() < value)
   {
      if (FAILED(context.device_12->GetDeviceRemovedReason()))
         return true;
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline || FAILED(context.fence_12->SetEventOnCompletion(value, context.fence_event)))
      {
         LogError(context, std::format("Timed out waiting for DX12 GPU work (fence {}, completed {})", value, context.fence_12->GetCompletedValue()));
         return false;
      }
      WaitForSingleObject(context.fence_event, DWORD(deadline - now));
   }
   return true;
}

constexpr std::array<std::string_view, size_t(TextureSlot::Count)> SLOT_NAMES = {
   "SR color", "Scene depth", "Scene motion vectors", "SR exposure", "SR reactive", "SR transparency", "SR output", "FG hudless", "FG UI", "FG back buffer"};
constexpr uint64_t TEST_KEY = "d3d12_interop_test"_h;

uint64_t GetKey(const Context& context, const SharedTexture& texture)
{
   const size_t slot = size_t(&texture - context.textures.data());
   return slot < context.textures.size() ? Utils::Hash::Name(std::format("d3d12_interop_{}", slot)) : TEST_KEY;
}

std::string_view GetName(const Context& context, const SharedTexture& texture)
{
   const size_t slot = size_t(&texture - context.textures.data());
   return slot < SLOT_NAMES.size() ? SLOT_NAMES[slot] : "D3D12 interop test";
}

Resources::Allocator::D3D11::SharedWith GetSharedWith(const Context& context)
{
   return {.device = context.device_12.Get(), .fence = context.fence_12.Get(), .fence_value = context.fence_value};
}

bool CreateSharedTexture(Context& context, SharedTexture& texture, UINT width, UINT height, DXGI_FORMAT format, bool unordered_access)
{
   using Resources::Allocator::Usage;
   const std::optional<Resources::Allocator::D3D11::Texture> created = Resources::Allocator::D3D11::Acquire(context.device_11.Get(), GetKey(context, texture),
      {.name = GetName(context, texture),
         .width = width,
         .height = height,
         .format = format,
         .usage = Usage::ShaderRead | (unordered_access ? Usage::UnorderedAccess : Usage::None),
         .sharing = Resources::Allocator::Sharing::D3D12},
      GetSharedWith(context));
   texture = {};
   if (!created || !created->shared || (unordered_access && !created->uav))
   {
      LogError(context, std::format("Failed to share DX11 texture with DX12 ({}x{}, format {})", width, height, int(format)));
      return false;
   }
   texture.resource_11 = created->resource;
   texture.resource_12 = created->shared;
   texture.uav_11 = created->uav;
   texture.width = width;
   texture.height = height;
   texture.format = format;
   return true;
}

} // namespace

bool Init(Context& context, ID3D11Device* device, IDXGIAdapter* adapter)
{
   if (context.initialized)
      return !context.poisoned;
   if (!device)
      return false;

   Hooks::Scope::Guard scope;
   context.device_11 = device;
   ComPtr<ID3D11Device5> device_11_5;
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device_11_5))))
   {
      Log::Error("D3D12Interop: ID3D11Device5 is not supported, cannot share fences");
      return false;
   }

   context.adapter = adapter;
   ComPtr<IDXGIDevice> dxgi_device;
   if (!context.adapter && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))))
      dxgi_device->GetAdapter(&context.adapter);

   HMODULE d3d12_module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
   const auto d3d12_create_device = d3d12_module ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(d3d12_module, "D3D12CreateDevice")) : nullptr;
   if (!context.adapter || FAILED(context.adapter->GetDesc(&context.adapter_desc)) || !d3d12_create_device)
   {
      Log::Error("D3D12Interop: failed to retrieve DX11 adapter or load System32 d3d12.dll");
      return false;
   }

   const HRESULT create_hr = d3d12_create_device(context.adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&context.device_12));
   if (FAILED(create_hr))
   {
      Log::Error("D3D12Interop: D3D12CreateDevice failed (0x{:08X})", uint32_t(create_hr));
      return false;
   }
   const LUID device_12_luid = context.device_12->GetAdapterLuid();
   if (device_12_luid.LowPart != context.adapter_desc.AdapterLuid.LowPart || device_12_luid.HighPart != context.adapter_desc.AdapterLuid.HighPart)
   {
      Log::Error("D3D12Interop: DX12 device adapter does not match DX11 adapter");
      return false;
   }

   const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
   HRESULT hr = context.device_12->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&context.command_queue));
   for (auto& allocator : context.command_allocators)
   {
      if (SUCCEEDED(hr))
         hr = context.device_12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
   }
   if (SUCCEEDED(hr))
      hr = context.device_12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.command_allocators[0].Get(), nullptr, IID_PPV_ARGS(&context.command_list));
   if (SUCCEEDED(hr))
      hr = context.command_list->Close();
   HANDLE fence_handle = nullptr;
   if (SUCCEEDED(hr))
      hr = context.device_12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&context.fence_12));
   if (SUCCEEDED(hr))
      hr = context.device_12->CreateSharedHandle(context.fence_12.Get(), nullptr, GENERIC_ALL, nullptr, &fence_handle);
   if (SUCCEEDED(hr))
   {
      hr = device_11_5->OpenSharedFence(fence_handle, IID_PPV_ARGS(&context.fence_11));
      CloseHandle(fence_handle);
   }
   if (SUCCEEDED(hr))
   {
      context.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      hr = context.fence_event ? S_OK : HRESULT_FROM_WIN32(GetLastError());
   }
   if (FAILED(hr))
   {
      Log::Error("D3D12Interop: failed to create DX12 queue/command list/shared fence (0x{:08X})", uint32_t(hr));
      Deinit(context);
      return false;
   }

   SharedTexture test_texture;
   const bool shared = CreateSharedTexture(context, test_texture, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, true);
   Resources::Allocator::D3D11::Release(device, TEST_KEY);
   if (!shared)
   {
      Deinit(context);
      return false;
   }
   context.initialized = true;
   Log::Info("D3D12Interop: initialized");
   return true;
}

bool WaitForIdle(Context& context)
{
   return !context.poisoned && (!context.fence_12 || WaitForFence(context, context.fence_value));
}

void Deinit(Context& context)
{
   // Idle by now: the slots' D3D12 sides go with the D3D12 device
   if (context.device_11)
   {
      for (const SharedTexture& texture : context.textures)
         Resources::Allocator::D3D11::Release(context.device_11.Get(), GetKey(context, texture));
   }
   if (context.fence_event)
      CloseHandle(context.fence_event);
   context = {};
}

bool UpdateSharedTexture(Context& context, SharedTexture& texture, UINT width, UINT height, DXGI_FORMAT format, bool unordered_access)
{
   if (texture.resource_11 && texture.width == width && texture.height == height && texture.format == format && (texture.uav_11 != nullptr) == unordered_access)
      return true;
   return CreateSharedTexture(context, texture, width, height, format, unordered_access);
}

bool UpdateSharedTextureFrom(Context& context, SharedTexture& texture, ID3D11Resource* source, bool is_depth, bool unordered_access)
{
   ComPtr<ID3D11Texture2D> source_texture;
   if (FAILED(source->QueryInterface(IID_PPV_ARGS(&source_texture))))
   {
      LogError(context, "Input/output resource is not a 2D texture");
      return false;
   }
   D3D11_TEXTURE2D_DESC source_desc = {};
   source_texture->GetDesc(&source_desc);
   const bool is_srgb = Utils::Format::DXGI::GetEncoding(source_desc.Format) == Utils::Format::DXGI::Encoding::UnormSrgb;
   if (!is_depth && (source_desc.MipLevels != 1 || source_desc.ArraySize != 1 || source_desc.SampleDesc.Count != 1 || is_srgb))
   {
      LogError(context, std::format("Unsupported texture (mips {}, array {}, samples {}, format {})", source_desc.MipLevels, source_desc.ArraySize, source_desc.SampleDesc.Count, int(source_desc.Format)));
      return false;
   }
   const DXGI_FORMAT format = is_depth ? DXGI_FORMAT_R32_FLOAT : Utils::Format::DXGI::GetDefaultTyped(source_desc.Format);
   return UpdateSharedTexture(context, texture, source_desc.Width, source_desc.Height, format, unordered_access);
}

namespace {
bool CopyDepth(Context& context, SharedTexture& texture, ID3D11DeviceContext* device_context, ID3D11Resource* source)
{
   const Shaders::D3D11::Live* live_cs = Resources::Database::D3D11::GetShader(context.device_11.Get(), COPY_DEPTH_CS_HASH);
   if (!live_cs || !live_cs->object)
      return false;
   auto* depth_copy_cs = static_cast<ID3D11ComputeShader*>(live_cs->object.Get());

   Hooks::Scope::Guard scope;
   if (!context.depth_source_srv || context.depth_source.Get() != source)
   {
      context.depth_source_srv.Reset();
      context.depth_source = source;
      D3D11_TEXTURE2D_DESC desc = {};
      static_cast<ID3D11Texture2D*>(source)->GetDesc(&desc);
      D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
      srv_desc.Format = desc.Format == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_R16_UNORM : Utils::Format::DXGI::GetDefaultTyped(desc.Format);
      srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      srv_desc.Texture2D.MipLevels = 1;
      HRESULT hr = E_INVALIDARG;
      if (desc.SampleDesc.Count == 1)
         hr = context.device_11->CreateShaderResourceView(source, &srv_desc, &context.depth_source_srv);
      if (FAILED(hr))
      {
         LogError(context, std::format("Failed to create depth SRV (format {}, samples {}), hr = {:#010x}", int(desc.Format), desc.SampleDesc.Count, uint32_t(hr)));
         context.depth_source.Reset();
         return false;
      }
   }

   // This copy also runs before SR saves its state, or with SR disabled for FG.
   Luma::Draw::D3D11::StateStack saved{.mask = {.shaders = Shaders::COMPUTE_STAGES,
                                          .shader_resources = Shaders::COMPUTE_STAGES,
                                          .shader_resource_slots = {0, 1},
                                          .unordered_access = {ShaderStage::Pixel, ShaderStage::Compute},
                                          .targets = true}};
   Luma::Draw::D3D11::Save(device_context, saved);
   device_context->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView* const depth_srv = context.depth_source_srv.Get();
   ID3D11UnorderedAccessView* const depth_uav = texture.uav_11.Get();
   device_context->CSSetShader(depth_copy_cs, nullptr, 0);
   device_context->CSSetShaderResources(0, 1, &depth_srv);
   device_context->CSSetUnorderedAccessViews(0, 1, &depth_uav, nullptr);
   device_context->Dispatch((texture.width + 7) / 8, (texture.height + 7) / 8, 1);
   // Release our views before restoring outputs that may alias the depth input.
   ID3D11ShaderResourceView* const no_srv = nullptr;
   ID3D11UnorderedAccessView* const no_uav = nullptr;
   device_context->CSSetShaderResources(0, 1, &no_srv);
   device_context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
   Luma::Draw::D3D11::Restore(device_context, saved);
   return true;
}
} // namespace

bool CopyInput(Context& context, TextureSlot slot, ID3D11DeviceContext* device_context, ID3D11Resource* source)
{
   if (!source || !device_context || slot >= TextureSlot::Output)
      return false;
   const size_t index = size_t(slot);
   const bool scene_input = slot == TextureSlot::Depth || slot == TextureSlot::MotionVectors;
   if (scene_input && context.copied_from[index] == source)
      return true;
   const bool is_depth = slot == TextureSlot::Depth;
   SharedTexture& target = context.textures[index];
   if (!UpdateSharedTextureFrom(context, target, source, is_depth, is_depth))
      return false;
   if (is_depth)
   {
      if (!CopyDepth(context, target, device_context, source))
         return false;
   }
   else
   {
      Hooks::Scope::Guard scope;
      device_context->CopyResource(target.resource_11.Get(), source);
   }
   if (scene_input)
      context.copied_from[index] = source;
   return true;
}

void NewFrame(ID3D11Device* device)
{
   if (Context* context = Find(device))
      context->copied_from = {};
}

ID3D12GraphicsCommandList* BeginCommandList(Context& context, ID3D11DeviceContext* device_context)
{
   Hooks::Scope::Guard scope;
   Resources::Allocator::D3D11::ReleaseRetired(context.device_11.Get());

   ComPtr<ID3D11DeviceContext4> device_context_4;
   HRESULT hr = device_context->QueryInterface(IID_PPV_ARGS(&device_context_4));
   if (SUCCEEDED(hr))
      hr = device_context_4->Signal(context.fence_11.Get(), context.fence_value + 1);
   if (FAILED(hr))
   {
      LogError(context, std::format("Failed to signal DX11 fence (0x{:08X})", uint32_t(hr)));
      return nullptr;
   }
   context.fence_value++;
   device_context->Flush();

   context.command_allocator_index = (context.command_allocator_index + 1) % COMMAND_ALLOCATORS_COUNT;
   ID3D12CommandAllocator* const allocator = context.command_allocators[context.command_allocator_index].Get();
   hr = WaitForFence(context, context.command_allocators_fence_values[context.command_allocator_index]) ? S_OK : HRESULT_FROM_WIN32(WAIT_TIMEOUT);
   if (SUCCEEDED(hr))
      hr = allocator->Reset();
   if (SUCCEEDED(hr))
      hr = context.command_list->Reset(allocator, nullptr);
   if (FAILED(hr))
   {
      LogError(context, std::format("Failed to reset DX12 command list (0x{:08X})", uint32_t(hr)));
      return nullptr;
   }
   return context.command_list.Get();
}

bool ExecuteCommandList(Context& context, ID3D11DeviceContext* device_context)
{
   Hooks::Scope::Guard scope;
   const UINT64 inputs_ready = context.fence_value;
   const UINT64 output_ready = inputs_ready + 1;
   HRESULT hr = context.command_list->Close();
   if (SUCCEEDED(hr))
      hr = context.command_queue->Wait(context.fence_12.Get(), inputs_ready);
   if (FAILED(hr))
   {
      LogError(context, std::format("Failed to submit DX12 work (0x{:08X})", uint32_t(hr)));
      return false;
   }
   ID3D12CommandList* const command_lists[] = {context.command_list.Get()};
   context.command_queue->ExecuteCommandLists(1, command_lists);
   hr = context.command_queue->Signal(context.fence_12.Get(), output_ready);
   ComPtr<ID3D11DeviceContext4> device_context_4;
   if (SUCCEEDED(hr))
   {
      context.fence_value = output_ready;
      context.command_allocators_fence_values[context.command_allocator_index] = output_ready;
      hr = device_context->QueryInterface(IID_PPV_ARGS(&device_context_4));
   }
   if (SUCCEEDED(hr))
      hr = device_context_4->Wait(context.fence_11.Get(), output_ready);
   if (FAILED(hr))
   {
      LogError(context, std::format("Failed to sync DX12 work with DX11 (0x{:08X})", uint32_t(hr)));
      context.poisoned = true;
      return false;
   }
   return true;
}

bool ExecuteCommandListAsync(Context& context, ID3D11DeviceContext* device_context)
{
   if (!context.initialized || context.poisoned || !context.command_list || !device_context)
      return false;
   Hooks::Scope::Guard scope;
   HRESULT hr = context.command_list->Close();
   const UINT64 inputs_ready = context.fence_value + 1;
   const UINT64 output_ready = inputs_ready + 1;
   ComPtr<ID3D11DeviceContext4> device_context_4;
   if (SUCCEEDED(hr))
      hr = device_context->QueryInterface(IID_PPV_ARGS(&device_context_4));
   if (SUCCEEDED(hr))
      hr = device_context_4->Signal(context.fence_11.Get(), inputs_ready);
   if (SUCCEEDED(hr))
      hr = context.command_queue->Wait(context.fence_12.Get(), inputs_ready);
   if (FAILED(hr))
   {
      LogError(context, std::format("Failed to submit async DX12 work (0x{:08X})", uint32_t(hr)));
      return false;
   }
   ID3D12CommandList* const command_lists[] = {context.command_list.Get()};
   context.command_queue->ExecuteCommandLists(1, command_lists);
   hr = context.command_queue->Signal(context.fence_12.Get(), output_ready);
   if (SUCCEEDED(hr))
   {
      context.fence_value = output_ready;
      context.command_allocators_fence_values[context.command_allocator_index] = output_ready;
   }
   return SUCCEEDED(hr);
}

Context* GetOrCreate(ID3D11Device* device)
{
   if (!device)
      return nullptr;
   return Hooks::Lifetime::GetOrCreateState<Context>(device, [] { return new Context(); });
}

Context* Find(ID3D11Device* device)
{
   return device ? Hooks::Lifetime::GetState<Context>(device) : nullptr;
}

void Release(ID3D11Device* device)
{
   Context* context = Find(device);
   if (!context)
      return;
   if (context->initialized && WaitForIdle(*context))
      Deinit(*context);
}
} // namespace D3D12Interop
} // namespace D3D11
} // namespace Display
} // namespace Luma
