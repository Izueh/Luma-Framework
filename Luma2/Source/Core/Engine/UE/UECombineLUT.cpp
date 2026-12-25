#include "Engine/UE/CombineLUT.hpp"

#include "Display/DisplayMode.hpp"
#include "Engine/UE/ConsoleManager.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12RootSignatures.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "System/Modules.hpp"
#include "Utils/Hash.hpp"
#include "../../../../../Source/External/WDK/includes/d3d11TokenizedProgramFormat.hpp"

#include <atomic>
#include <bit>
#include <cstring>
#include <format>

namespace Luma {
namespace Engine {
namespace UE {

uint64_t RegisterShader(uint32_t key, std::string_view file, std::string_view entry, bool compute, ShaderDefines defines, std::string_view game_define)
{
   auto name = std::format("Unreal_{:08X}", key);
   if (!game_define.empty())
      defines.emplace_back(game_define, "1");
   std::vector<std::pair<std::string_view, std::string_view>> views(defines.begin(), defines.end());
   Shaders::Files::AddCustom({.name = name, .file = file, .target = compute ? "cs_5_0" : "ps_5_0", .entry = entry, .defines = views});
   return Utils::Hash::Name(name);
}

bool BindShader(const Game::D3D11::Call& call, uint64_t hash, ShaderStage stage)
{
   const auto* live = Resources::Database::D3D11::GetShader(call.device, hash);
   if (!live || !live->compiled)
      return false;
   Shaders::D3D11::Bind(call.context, stage, live->object.Get());
   Resources::Database::D3D11::BindRequested(call.context, stage, *live->compiled, {});
   return true;
}

Game::DrawResult ReplacePixelShader(const Game::D3D11::Call& call, uint64_t hash)
{
   Draw::D3D11::StateStack saved;
   Draw::D3D11::Save(call.context, saved);
   if (!BindShader(call, hash, ShaderStage::Pixel))
      return Game::DrawResult::None;
   Draw::RunOriginal(call);
   Draw::D3D11::Restore(call.context, saved);
   return Game::DrawResult::Replaced;
}

namespace CombineLUT {

struct Capture
{
   Microsoft::WRL::ComPtr<ID3D11Resource> source;
   std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, 3> buffers;
   std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 5> textures;
   std::array<Microsoft::WRL::ComPtr<ID3D11SamplerState>, 5> samplers;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output;
   uint64_t program = 0;
   UINT size = 0;
   bool flat = false;
   bool pending_rebuild = true;
   uint8_t built_mode = 0;
};

struct CaptureD3D12
{
   // Identity-only pointer to avoid extending game LUT texture lifetime.
   const void* source = nullptr;
   std::array<Hooks::Lifetime::D3D12::RetainedObject, 3> buffers;
   std::array<std::byte*, 3> buffer_mapped = {};
   std::array<uint32_t, 3> buffer_sizes = {};
   std::array<D3D12_GPU_VIRTUAL_ADDRESS, 3> buffer_addresses = {};
   std::array<bool, 3> buffer_upload = {};
   std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 5> textures;
   std::array<std::optional<D3D12_SHADER_RESOURCE_VIEW_DESC>, 5> texture_descs;
   uint64_t lut_key = 0;
   uint8_t slot_id = 0;
   uint64_t program = 0;
   UINT size = 0;
   bool flat = false;
   bool pending_rebuild = true;
   uint8_t built_mode = 0;
};

namespace {

// Constants
constexpr uint32_t FALLBACK = 0xCF000000;
constexpr uint32_t CBV_RING_SIZE = 512 * 1024;

// Types
using Call = Game::D3D11::Call;
using Microsoft::WRL::ComPtr;

// Stock UE4 register and component mask for "WhiteTemp" and "OutputDevice".
// Parameters added in between the stock ones shift them, so if they aren't where expected, the game modified the LUT builder.
struct StockLUTAnchors
{
   uint32_t white_temp_register, white_temp_mask, output_device_register, output_device_mask;
};

struct CachedLutPso
{
   std::shared_ptr<const Shaders::CompiledShader> shader;
   Hooks::Lifetime::D3D12::RetainedObject pso;
   std::vector<uint32_t> entries;
};

struct LutComputeCache
{
   std::mutex mutex;
   bool released = false;
   ComPtr<ID3D12RootSignature> root_signature;
   bool root_failed = false;
   ComPtr<ID3D12Resource> dummy_cbv;
   D3D12_GPU_VIRTUAL_ADDRESS dummy_cbv_address = 0;
   Hooks::Lifetime::D3D12::RetainedObject cbv_ring;
   std::byte* cbv_ring_mapped = nullptr;
   D3D12_GPU_VIRTUAL_ADDRESS cbv_ring_base = 0;
   uint32_t cbv_ring_offset = 0;
   std::unordered_map<uint64_t, std::shared_ptr<CachedLutPso>> psos;
};

// State
std::atomic<bool> g_use_legacy_hdr = false;
std::atomic<uint64_t> g_rebuild_generation = 0;
std::atomic<uint32_t> g_tracked_builders = 0;
std::atomic<uint32_t> g_non_stock_builders = 0;
std::atomic<uint64_t> g_rebuild_count = 0;
std::atomic<uint8_t> g_last_mode = 0; // 0 = waiting, 1 = direct, 2 = legacy, 3 = disabled
std::atomic<bool> g_initialized = false;
std::atomic<bool> g_logged_direct_builder = false;

// Helpers
constexpr std::optional<StockLUTAnchors> GetStockLUTAnchors(uint16_t version)
{
   constexpr uint32_t x = D3D10_SB_OPERAND_4_COMPONENT_MASK_X;
   constexpr uint32_t y = D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
   constexpr uint32_t z = D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
   constexpr uint32_t w = D3D10_SB_OPERAND_4_COMPONENT_MASK_W;
   if (version < 408 || version > 427)
      return std::nullopt;
   if (version <= 413)
      return StockLUTAnchors{35, x, 40, w};
   if (version <= 418)
      return StockLUTAnchors{35, x, 56, z};
   if (version == 419)
      return StockLUTAnchors{36, x, 57, z};
   if (version <= 423)
      return StockLUTAnchors{44, x, 65, z};
   if (version <= 426)
      return StockLUTAnchors{44, y, 65, z};
   return StockLUTAnchors{44, z, 65, z};
}

// DXBC operands with fixed indices into the packed global constant buffer.
void VisitCb0Reads(const auto& word, size_t begin, size_t end, const auto& visit)
{
   for (size_t j = begin; j + 2 < end; ++j)
   {
      const uint32_t operand = word(j);
      if (DECODE_D3D10_SB_OPERAND_TYPE(operand) != D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER ||
         DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand) != D3D10_SB_OPERAND_INDEX_2D ||
         DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32 ||
         DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
         continue;

      size_t index = j + 1;
      for (uint32_t token = operand; index < end && DECODE_IS_D3D10_SB_OPERAND_EXTENDED(token);)
         token = word(index++);
      if (index + 1 >= end || word(index) != 0)
         continue;

      uint32_t mask = 0;
      switch (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(operand))
      {
      case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE:
         mask = D3D10_SB_OPERAND_4_COMPONENT_MASK_X << DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(operand);
         break;
      case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE:
         for (uint32_t channel = 0; channel < 4; ++channel)
            mask |= D3D10_SB_OPERAND_4_COMPONENT_MASK_X << DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(operand, channel);
         break;
      default:
         mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(operand);
         break;
      }
      visit(word(index + 1), mask);
   }
}

uint64_t RegisterProgram(const Options& options, Permutation p)
{
   const bool legacy = IsGradingOnlyLegacyVersion(p.version);
   if (!legacy)
   {
      p.call_type = p.stage == Stage::Pixel ? CallType::LumaForceCompute : CallType::Luma;
      p.stage = Stage::Compute;
   }
   const auto raw = p.Defines();
   ShaderDefines defines(raw.begin(), raw.end());
   if (p.skip_temperature)
      defines.emplace_back("SKIP_TEMPERATURE", "1");
   defines.emplace_back("LUMA_UE_FIX_EARLY_LOG", HasUpgrade(options.upgrades, Upgrades::FixEarlyLog) ? "1" : "0");
   defines.emplace_back("LUMA_UE_FIX_LUT_OUTPUT_SCALE", HasUpgrade(options.upgrades, Upgrades::FixOutputScale) ? "1" : "0");
   defines.emplace_back("LUMA_UE_LOG_RANGE", std::to_string(GetLogRange(options.upgrades)));
   if (!IsShaderLUTSizeVariable(p.version) && !legacy)
      defines.emplace_back("LUMA_UE_LUT_SIZE", std::to_string(GetLUTSize(options.upgrades)));
   return RegisterShader(p.Key(), "UE/Luma_CombineLUT.hlsl", p.EntryPoint(), !legacy, std::move(defines), options.game_define);
}

uint64_t RegisterFallback(const Options& options, bool flat)
{
   ShaderDefines defines{
      {"DIMENSIONS_2D", flat ? "1" : "0"},
      {"LUMA_UE_FIX_LUT_OUTPUT_SCALE", HasUpgrade(options.upgrades, Upgrades::FixOutputScale) ? "1" : "0"},
      {"LUMA_UE_LUT_LOG_ZERO_OFFSET", options.version >= 416 || HasUpgrade(options.upgrades, Upgrades::FixEarlyLog) ? "1" : "0"},
      {"LUMA_UE_LOG_RANGE", std::to_string(GetLogRange(options.upgrades))}};
   return RegisterShader(FALLBACK + uint32_t(flat), "UE/Luma_UpgradeTonemapLUT.hlsl", "main", true, std::move(defines), options.game_define);
}

bool HasTriple(std::span<const uint8_t> code, uint32_t value)
{
   const std::array<uint32_t, 3> triple{value, value, value};
   for (size_t i = 0; i + sizeof(triple) <= code.size(); i += 4)
      if (!std::memcmp(code.data() + i, triple.data(), sizeof(triple)))
         return true;
   return false;
}

bool Describe(ID3D11Resource* source, bool& flat, UINT& size)
{
   ComPtr<ID3D11Texture3D> volume;
   if (SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&volume))))
   {
      D3D11_TEXTURE3D_DESC d{};
      volume->GetDesc(&d);
      if (d.Width != d.Height || d.Height != d.Depth)
         return false;
      size = d.Height;
      flat = false;
   }
   else
   {
      ComPtr<ID3D11Texture2D> texture;
      if (FAILED(source->QueryInterface(IID_PPV_ARGS(&texture))))
         return false;
      D3D11_TEXTURE2D_DESC d{};
      texture->GetDesc(&d);
      if (d.Width != d.Height * d.Height || d.ArraySize != 1)
         return false;
      size = d.Height;
      flat = true;
   }
   return size >= 16 && size <= 256;
}

bool Allocate(ID3D11Device* device, Capture& capture)
{
   constexpr UINT flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
   constexpr auto format = DXGI_FORMAT_R16G16B16A16_FLOAT;
   const auto n = capture.size;
   ComPtr<ID3D11Resource> resource;
   if (capture.flat)
   {
      D3D11_TEXTURE2D_DESC d{n * n, n, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, flags};
      ComPtr<ID3D11Texture2D> tex;
      if (FAILED(device->CreateTexture2D(&d, nullptr, &tex)))
         return false;
      resource = tex;
   }
   else
   {
      D3D11_TEXTURE3D_DESC d{n, n, n, 1, format, D3D11_USAGE_DEFAULT, flags};
      ComPtr<ID3D11Texture3D> tex;
      if (FAILED(device->CreateTexture3D(&d, nullptr, &tex)))
         return false;
      resource = tex;
   }
   return SUCCEEDED(device->CreateShaderResourceView(resource.Get(), nullptr, &capture.view)) &&
      SUCCEEDED(device->CreateUnorderedAccessView(resource.Get(), nullptr, &capture.output));
}

// UE reuses its dynamic globals buffers before the tonemapper runs. Keep GPU copies of the bound ranges.
bool Snapshot(const Call& call, Capture& capture)
{
   auto* context = call.context;
   ComPtr<ID3D11DeviceContext1> ranged;
   context->QueryInterface(IID_PPV_ARGS(&ranged));
   for (UINT i = 0; i < capture.buffers.size(); ++i)
   {
      ComPtr<ID3D11Buffer> buffer;
      UINT first = 0, count = 0;
      if (ranged)
      {
         if (call.dispatch)
            ranged->CSGetConstantBuffers1(i, 1, &buffer, &first, &count);
         else
            ranged->PSGetConstantBuffers1(i, 1, &buffer, &first, &count);
      }
      else if (call.dispatch)
         context->CSGetConstantBuffers(i, 1, &buffer);
      else
         context->PSGetConstantBuffers(i, 1, &buffer);
      if (!buffer)
      {
         capture.buffers[i].Reset();
         continue;
      }
      D3D11_BUFFER_DESC desc{};
      buffer->GetDesc(&desc);
      if (first * 16 >= desc.ByteWidth)
         return false;
      const UINT length = std::min(desc.ByteWidth - first * 16, count ? count * 16 : 65536u);
      D3D11_BUFFER_DESC copy{length, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
      D3D11_BUFFER_DESC prior{};
      if (capture.buffers[i])
         capture.buffers[i]->GetDesc(&prior);
      if (prior.ByteWidth != length && FAILED(call.device->CreateBuffer(&copy, nullptr, capture.buffers[i].ReleaseAndGetAddressOf())))
         return false;
      D3D11_BOX box{first * 16, 0, 0, first * 16 + length, 1, 1};
      context->CopySubresourceRegion(capture.buffers[i].Get(), 0, 0, 0, 0, buffer.Get(), 0, length == desc.ByteWidth ? nullptr : &box);
   }
   for (UINT i = 0; i < capture.textures.size(); ++i)
   {
      if (call.dispatch)
      {
         context->CSGetShaderResources(i, 1, capture.textures[i].ReleaseAndGetAddressOf());
         context->CSGetSamplers(i, 1, capture.samplers[i].ReleaseAndGetAddressOf());
      }
      else
      {
         context->PSGetShaderResources(i, 1, capture.textures[i].ReleaseAndGetAddressOf());
         context->PSGetSamplers(i, 1, capture.samplers[i].ReleaseAndGetAddressOf());
      }
   }
   return capture.buffers[0] != nullptr;
}

bool DescribeD3D12(ID3D12Resource* source, bool& flat, UINT& size)
{
   if (!source)
      return false;
   const D3D12_RESOURCE_DESC d = source->GetDesc();
   if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
   {
      if (d.Width != d.Height || d.Height != d.DepthOrArraySize)
         return false;
      size = d.Height;
      flat = false;
   }
   else if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
   {
      if (d.Width != uint64_t(d.Height) * d.Height || d.DepthOrArraySize != 1)
         return false;
      size = d.Height;
      flat = true;
   }
   else
      return false;
   return size >= 16 && size <= 256;
}

bool AllocateCbvRingSlice(ID3D12Device* device, ID3D12GraphicsCommandList* list, LutComputeCache& cache, uint32_t aligned, std::byte*& out_mapped, D3D12_GPU_VIRTUAL_ADDRESS& out_address)
{
   if (aligned == 0 || aligned > CBV_RING_SIZE)
      return false;
   std::scoped_lock lock(cache.mutex);
   if (cache.released)
      return false;
   if (!cache.cbv_ring_mapped)
   {
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD};
      const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, CBV_RING_SIZE, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
      ComPtr<ID3D12Resource> ring;
      void* mapped = nullptr;
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ring))) ||
         FAILED(ring->Map(0, nullptr, &mapped)))
         return false;
      cache.cbv_ring_base = ring->GetGPUVirtualAddress();
      cache.cbv_ring_mapped = static_cast<std::byte*>(mapped);
      cache.cbv_ring_offset = 0;
      Hooks::Lifetime::D3D12::Replace(cache.cbv_ring, std::move(ring));
   }
   if (cache.cbv_ring_offset + aligned > CBV_RING_SIZE)
      cache.cbv_ring_offset = 0;
   const uint32_t offset = cache.cbv_ring_offset;
   cache.cbv_ring_offset += aligned;
   if (!Hooks::Lifetime::D3D12::Reference(list, cache.cbv_ring))
      return false;
   out_mapped = cache.cbv_ring_mapped + offset;
   out_address = cache.cbv_ring_base + offset;
   return true;
}

bool SnapshotD3D12(const Game::D3D12::Call& call, CaptureD3D12& capture)
{
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   ID3D12Device* const device = call.device;
   ID3D12GraphicsCommandList* const list = call.command_list;
   LutComputeCache* const cache = Hooks::Lifetime::GetOrCreateStateCached<LutComputeCache>(device);
   if (!cache)
      return false;
   const Shaders::Database::D3D12::Pipeline* const tracked = Shaders::Variants::D3D12::GetBoundPipeline(list).tracked;
   const Shaders::Database::Shader* const shader = tracked ? tracked->shaders[size_t(stage)] : nullptr;
   constexpr uint64_t CBV_ALIGN = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
   constexpr uint32_t MAX_CBV = 65536u;
   for (UINT i = 0; i < capture.buffers.size(); ++i)
   {
      if (shader && !shader->declared.HasCBV(i))
      {
         capture.buffer_addresses[i] = 0;
         capture.buffer_sizes[i] = 0;
         capture.buffer_mapped[i] = nullptr;
         capture.buffer_upload[i] = false;
         Hooks::Lifetime::D3D12::Replace(capture.buffers[i], nullptr);
         continue;
      }
      const auto bound = Resources::Database::D3D12::FindBoundCBuffer(list, stage, i);
      if (!bound || bound->address == 0 || bound->size == 0)
      {
         capture.buffer_addresses[i] = 0;
         capture.buffer_sizes[i] = 0;
         capture.buffer_mapped[i] = nullptr;
         capture.buffer_upload[i] = false;
         Hooks::Lifetime::D3D12::Replace(capture.buffers[i], nullptr);
         continue;
      }
      const uint32_t copy_size = std::min<uint32_t>(bound->size, MAX_CBV);
      const uint32_t aligned = uint32_t((uint64_t(copy_size) + CBV_ALIGN - 1) / CBV_ALIGN * CBV_ALIGN);
      if (bound->mapped)
      {
         if (capture.buffer_upload[i] && capture.buffer_mapped[i] && capture.buffer_sizes[i] >= copy_size &&
            std::memcmp(capture.buffer_mapped[i], bound->mapped, copy_size) == 0)
         {
            Hooks::Lifetime::D3D12::Reference(list, cache->cbv_ring);
            continue;
         }
         std::byte* mapped = nullptr;
         D3D12_GPU_VIRTUAL_ADDRESS gpu_address = 0;
         if (!AllocateCbvRingSlice(device, list, *cache, aligned, mapped, gpu_address))
            return false;
         std::memcpy(mapped, bound->mapped, copy_size);
         if (aligned > copy_size)
            std::memset(mapped + copy_size, 0, aligned - copy_size);
         capture.buffer_addresses[i] = gpu_address;
         capture.buffer_sizes[i] = aligned;
         capture.buffer_mapped[i] = mapped;
         capture.buffer_upload[i] = true;
         Hooks::Lifetime::D3D12::Replace(capture.buffers[i], nullptr);
      }
      else if (bound->resource)
      {
         const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
         const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, aligned, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
         ComPtr<ID3D12Resource> buffer;
         Hooks::Scope::Guard scope;
         if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))))
            return false;
         const D3D12_RESOURCE_BARRIER to_copy = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {bound->resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_SOURCE}};
         list->ResourceBarrier(1, &to_copy);
         list->CopyBufferRegion(buffer.Get(), 0, bound->resource.Get(), bound->offset, copy_size);
         const D3D12_RESOURCE_BARRIER back[2] = {
            {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {bound->resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER}},
            {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER}},
         };
         list->ResourceBarrier(2, back);
         capture.buffer_addresses[i] = buffer->GetGPUVirtualAddress();
         capture.buffer_sizes[i] = aligned;
         capture.buffer_mapped[i] = nullptr;
         capture.buffer_upload[i] = false;
         Hooks::Lifetime::D3D12::Replace(capture.buffers[i], std::move(buffer));
         Hooks::Lifetime::D3D12::Reference(list, capture.buffers[i]);
      }
      else
         return false;
   }
   for (UINT i = 0; i < capture.textures.size(); ++i)
   {
      if (shader && !shader->declared.HasSRV(i))
      {
         capture.textures[i].Reset();
         capture.texture_descs[i].reset();
         continue;
      }
      if (const auto srv = Resources::Database::D3D12::FindBoundSRV(list, stage, i); srv && srv->resource)
      {
         capture.textures[i] = srv->resource;
         capture.texture_descs[i] = srv->desc;
      }
      else
      {
         capture.textures[i].Reset();
         capture.texture_descs[i].reset();
      }
   }
   return capture.buffer_addresses[0] != 0;
}

ID3D12RootSignature* GetLutRootSignature(ID3D12Device* device, LutComputeCache& cache)
{
   if (cache.root_signature || cache.root_failed)
      return cache.root_signature.Get();
   cache.root_failed = true;
   const auto serialize = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
      System::Modules::FindExport(System::Modules::FindSystemModule(L"d3d12.dll"), "D3D12SerializeRootSignature"));
   if (!serialize)
      return nullptr;
   const D3D12_DESCRIPTOR_RANGE srv_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
   const D3D12_DESCRIPTOR_RANGE uav_range = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
   std::array<D3D12_ROOT_PARAMETER, 5> params = {};
   for (UINT i = 0; i < 3; ++i)
   {
      params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      params[i].Descriptor = {i, 0};
      params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
   }
   params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   params[3].DescriptorTable = {1, &srv_range};
   params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
   params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
   params[4].DescriptorTable = {1, &uav_range};
   params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

   std::array<D3D12_STATIC_SAMPLER_DESC, 5> samplers = {};
   for (UINT i = 0; i < samplers.size(); ++i)
   {
      samplers[i] = {
         .Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR,
         .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
         .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
         .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
         .MaxAnisotropy = 1,
         .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
         .BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK,
         .MaxLOD = D3D12_FLOAT32_MAX,
         .ShaderRegister = i,
         .RegisterSpace = 0,
         .ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL,
      };
   }
   const D3D12_ROOT_SIGNATURE_DESC desc = {UINT(params.size()), params.data(), UINT(samplers.size()), samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_NONE};
   ComPtr<ID3DBlob> blob;
   if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
      return nullptr;
   const std::span base_blob(static_cast<const uint8_t*>(blob->GetBufferPointer()), blob->GetBufferSize());
   const auto extended = Shaders::RootSignatures::D3D12::Extend(base_blob);
   if (extended.blob.empty())
      return nullptr;
   ComPtr<ID3D12RootSignature> root;
   {
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateRootSignature(0, extended.blob.data(), extended.blob.size(), IID_PPV_ARGS(&root))))
         return nullptr;
   }
   Shaders::Database::D3D12::TrackRootSignature(base_blob, root.Get(), extended.luma_parameter, extended.table, extended.static_samplers);
   const D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD};
   const D3D12_RESOURCE_DESC dummy_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, 1, 1, 1,
      DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
   ComPtr<ID3D12Resource> dummy;
   void* mapped = nullptr;
   {
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &dummy_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&dummy))) ||
         FAILED(dummy->Map(0, nullptr, &mapped)))
         return nullptr;
   }
   std::memset(mapped, 0, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
   cache.dummy_cbv_address = dummy->GetGPUVirtualAddress();
   cache.dummy_cbv = std::move(dummy);
   cache.root_signature = std::move(root);
   cache.root_failed = false;
   return cache.root_signature.Get();
}

std::shared_ptr<CachedLutPso> GetLutPso(ID3D12Device* device, LutComputeCache& cache, ID3D12RootSignature* root, uint64_t shader_hash)
{
   const auto entry = Resources::Database::Find(shader_hash);
   const auto store = Shaders::GetStore(device);
   if (!entry || !store)
      return nullptr;
   const auto shader = Resources::Database::GetShader(*store, *entry).compiled;
   if (!shader || shader->bytecode.empty())
      return nullptr;
   {
      std::scoped_lock lock(cache.mutex);
      if (cache.released)
         return nullptr;
      if (const auto it = cache.psos.find(shader_hash); it != cache.psos.end() && it->second->shader == shader)
         return it->second;
   }
   D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {.pRootSignature = root, .CS = {shader->bytecode.data(), shader->bytecode.size()}};
   ComPtr<ID3D12PipelineState> pipeline;
   {
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline))))
         return nullptr;
   }
   Resources::Database::D3D12::NamePipeline(pipeline.Get(), shader_hash);
   auto built = std::make_shared<CachedLutPso>();
   built->shader = shader;
   for (const auto& req : Resources::LumaCBuffers::GetRequests())
      built->entries.push_back(req.entry);
   for (const auto& req : shader->requests)
      if (!std::ranges::contains(built->entries, req.entry))
         built->entries.push_back(req.entry);
   Hooks::Lifetime::D3D12::Replace(built->pso, std::move(pipeline));
   std::scoped_lock lock(cache.mutex);
   if (cache.released)
      return nullptr;
   return cache.psos.insert_or_assign(shader_hash, std::move(built)).first->second;
}
} // namespace

// "check_stock_layout" verifies the UE4 parameters past the leading registers are in their stock places (disable it for games with a custom layout branch),
// and "modified_layout" is set if they aren't, meaning the game modified its LUT builder.
std::optional<Permutation> DeterminePermutationFromBytecode(uint16_t version, Stage stage, const void* code, size_t size, bool check_stock_layout, bool* modified_layout, Layout layout)
{
   if (modified_layout)
      *modified_layout = false;
   // UE3 LUT builders are detected directly inside UE3HDR.cpp.
   if (version == 300 || !IsSupportedVersion(version) || !code || size % 4 != 0)
      return std::nullopt;

   auto word = [&](size_t i) { uint32_t v; std::memcpy(&v, static_cast<const uint8_t*>(code) + i * 4, 4); return v; };
   uint32_t textures_2d = 0, textures_3d = 0, output_dimension = 0;
   std::array<uint32_t, 3> threads{};
   bool volume_input = false;
   const bool uses_stable_parameters = version >= 500;
   const uint32_t output_device_register = version == 500 ? 34 : version <= 505 ? 40
                                                                                : 42;
   const bool uses_modern_parameters = version >= 508;
   bool reads_output_device = false;
   bool reads_lut_inv_max = false, reads_shaper = false, reads_inv_lut_size_minus_one = false;
   // In UE4, "MappingPolynomial" is the first $Globals parameter the LUT builder reads (its x is always read),
   // so the lowest register read minus its stock position gives how many registers were declared before the stock parameters.
   const bool may_have_leading_registers = Permutation::CanHaveLeadingRegisters(version);
   const uint32_t mapping_polynomial_register = version >= 420 ? 26 : version >= 419 ? 18
                                                                                     : 17;
   uint32_t lowest_read_register = UINT32_MAX;
   uint32_t lowest_read_register_mask = 0;
   uint32_t cb0_register_count = 0;
   std::array<uint32_t, 128> read_masks{};
   const bool grounded_raster = layout == Layout::Grounded && version == 427 && stage == Stage::Pixel;
   bool tests_grounded_output_device = false;
   // White balance multiplies "WhiteTemp" by 1.4388 / 1.438 (~1.000556), so the cbuffer read in that instruction is "WhiteTemp"
   uint32_t white_temp_register = UINT32_MAX, white_temp_mask = 0;
   for (size_t i = 0, words = size / 4; i < words;)
   {
      const auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(word(i));
      size_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(word(i));
      if (opcode == D3D10_SB_OPCODE_CUSTOMDATA)
      {
         if (i + 1 >= words)
            return std::nullopt;
         length = word(i + 1);
      }
      if (length == 0 || length > words - i)
         return std::nullopt;
      if (opcode == D3D10_SB_OPCODE_DCL_RESOURCE || opcode == D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED)
      {
         if (length < 3 || DECODE_IS_D3D10_SB_OPCODE_EXTENDED(word(i)))
            return std::nullopt;
         const auto dimension = DECODE_D3D10_SB_RESOURCE_DIMENSION(word(i));
         const auto slot = word(i + 2);
         if (slot >= 16)
            return std::nullopt;
         if (opcode == D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED)
         {
            if (slot != 0)
               return std::nullopt;
            output_dimension = dimension;
         }
         else if (dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D)
            textures_2d |= 1u << slot;
         else if (dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D)
            textures_3d |= 1u << slot;
         else
            return std::nullopt;
      }
      // The declaration needs at least 4 DWORDs (opcode, operand, register index and system value). SV_RenderTargetArrayIndex identifies a volume LUT.
      else if (opcode == D3D10_SB_OPCODE_DCL_INPUT_PS_SIV && length >= 4)
         volume_input |= DECODE_D3D10_SB_NAME(word(i + length - 1)) == D3D10_SB_NAME_RENDER_TARGET_ARRAY_INDEX;
      else if (opcode == D3D11_SB_OPCODE_DCL_THREAD_GROUP && length == 4)
         threads = {word(i + 1), word(i + 2), word(i + 3)};
      else if (opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && length == 4 && word(i + 2) == 0)
         cb0_register_count = word(i + 3);
      // Stock UE5's sRGB specialization does not bind OutputDevice.
      if ((uses_modern_parameters || (uses_stable_parameters && !reads_output_device)) && opcode != D3D10_SB_OPCODE_CUSTOMDATA)
      {
         VisitCb0Reads(word, i + 1, i + length, [&](uint32_t reg, uint32_t mask) {
            if (reg == output_device_register)
               reads_output_device |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_W) != 0;
            if (uses_modern_parameters)
            {
               if (reg == 36)
                  reads_lut_inv_max |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) != 0;
               if (reg == 43)
                  reads_shaper |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_Z) != 0;
               if (reg == 44)
                  reads_inv_lut_size_minus_one |= (mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) != 0;
            }
         });
      }
      if (may_have_leading_registers && opcode != D3D10_SB_OPCODE_CUSTOMDATA && opcode != D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER)
      {
         bool white_balance_scale = false;
         for (size_t j = i + 1; j < i + length; ++j)
         {
            const float value = std::bit_cast<float>(word(j));
            white_balance_scale |= value > 1.00055f && value < 1.00056f;
         }
         VisitCb0Reads(word, i + 1, i + length, [&](uint32_t reg, uint32_t mask) {
            if (reg < lowest_read_register)
            {
               lowest_read_register = reg;
               lowest_read_register_mask = 0;
            }
            if (reg == lowest_read_register)
               lowest_read_register_mask |= mask;
            if (reg < read_masks.size())
               read_masks[reg] |= mask;
            tests_grounded_output_device |= grounded_raster && opcode == D3D10_SB_OPCODE_UGE &&
               reg == 66 && mask == D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
            if (white_balance_scale && white_temp_register == UINT32_MAX)
            {
               white_temp_register = reg;
               white_temp_mask = mask;
            }
         });
      }
      i += length;
   }

   const auto lut_count = uint8_t(std::popcount(textures_2d));
   const auto dimensions = stage == Stage::Compute
      ? (output_dimension == D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D ? Dimensions::Volume3D : Dimensions::Unwrapped2D)
      : (volume_input ? Dimensions::Volume3D : Dimensions::Unwrapped2D);
   // A stock ACES outer pass can use our no-grading Filmic permutation. It doesn't need the inner LUT.
   if (textures_3d && (!uses_modern_parameters || textures_2d))
      return std::nullopt;
   Permutation p{version, lut_count, dimensions, stage, Method::Filmic, uses_stable_parameters && !reads_output_device};
   if (may_have_leading_registers)
   {
      // A layout that starts before the stock one, or never reads "MappingPolynomial.x" first, isn't a shifted stock layout.
      if (lowest_read_register == UINT32_MAX || lowest_read_register < mapping_polynomial_register || (lowest_read_register_mask & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) == 0)
         return std::nullopt;
      const uint32_t leading_registers = lowest_read_register - mapping_polynomial_register;
      if (leading_registers > Permutation::max_leading_registers)
         return std::nullopt;
      p.leading_registers = uint8_t(leading_registers);

      // The LUT mixer reads "LUTWeights[0].x" (c27) and "OverlayColor.w" (c32), which come after all the stock globals
      if (IsGradingOnlyLegacyVersion(version) && check_stock_layout &&
         ((read_masks[27 + leading_registers] & D3D10_SB_OPERAND_4_COMPONENT_MASK_X) == 0 || (read_masks[32 + leading_registers] & D3D10_SB_OPERAND_4_COMPONENT_MASK_W) == 0))
      {
         if (modified_layout)
            *modified_layout = true;
         return std::nullopt;
      }
      if (const auto anchors = GetStockLUTAnchors(version); anchors && check_stock_layout)
      {
         const uint32_t white_temp_register_shifted = anchors->white_temp_register + leading_registers;
         const uint32_t output_device_register_shifted = anchors->output_device_register + leading_registers;
         const bool stock_white_temp = white_temp_register == white_temp_register_shifted && (white_temp_mask & anchors->white_temp_mask) != 0;
         bool compatible_output_device = output_device_register_shifted < read_masks.size() && (read_masks[output_device_register_shifted] & anchors->output_device_mask) != 0;

         // UE 4.27 skips white balance at neutral settings. Only bUseMobileTonemapper (.y) is read from this register then.
         constexpr uint32_t white_balance_lanes = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z | D3D10_SB_OPERAND_4_COMPONENT_MASK_W;
         p.skip_temperature = version == 427 && white_temp_register == UINT32_MAX && (read_masks[white_temp_register_shifted] & white_balance_lanes) == 0;

         // Use the full stock declaration as an upper bound. FXC can trim unused registers from the end of b0.
         uint32_t stock_register_count = 67;
         if (version <= 412)
            stock_register_count = 41;
         else if (version == 413)
            stock_register_count = 42;
         else if (version == 414)
            stock_register_count = 58; // Includes ACESInversion.
         else if (version <= 418)
            stock_register_count = 57;
         else if (version == 419)
            stock_register_count = 59;
         // The compute coordinates in 4.24-4.25 fit in the last pixel register.
         if (stage == Stage::Compute && version >= 416 && version != 424 && version != 425)
            ++stock_register_count;
         bool compatible_buffer = cb0_register_count <= leading_registers + stock_register_count;
         if (version == 420 && (layout == Layout::Oak))
         {
            // Oak inserts HDR parameters at c66 and leaves the stock color scale and overlay unused.
            constexpr uint32_t xy = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
            constexpr uint32_t zw = D3D10_SB_OPERAND_4_COMPONENT_MASK_Z | D3D10_SB_OPERAND_4_COMPONENT_MASK_W;
            constexpr uint32_t yzw = D3D10_SB_OPERAND_4_COMPONENT_MASK_Y | zw;
            // Extra registers after the known layout do not affect the fields we read.
            compatible_buffer = stage == Stage::Compute && cb0_register_count >= leading_registers + 69 &&
               (read_masks[67 + leading_registers] & xy) == xy && (read_masks[68 + leading_registers] & zw) == zw &&
               (read_masks[42 + leading_registers] & yzw) == 0 && read_masks[43 + leading_registers] == 0;
         }
         if (grounded_raster)
         {
            // Grounded moves OutputDevice to c66.z. Match the raster layout used by the replacement.
            compatible_output_device = tests_grounded_output_device;
            compatible_buffer = leading_registers == 0 && cb0_register_count == 68;
         }

         // Ghostwire Tokyo adds a register before the compute coordinates. We derive coordinates from the dispatch ID.
         constexpr uint32_t xy = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
         if (version == 427 && stage == Stage::Compute && leading_registers == 0 &&
            cb0_register_count == 69 && read_masks[67] == 0 && read_masks[68] == xy)
            compatible_buffer = true;
         if ((!stock_white_temp && !p.skip_temperature) || !compatible_output_device || !compatible_buffer)
         {
            if (modified_layout)
               *modified_layout = true;
            return std::nullopt;
         }
      }
   }

   if (!p.IsValid() || (version >= 508 && (stage != Stage::Compute || dimensions != DefaultDimensions)) || lut_count > MaxGradingLUTCount || textures_2d != ((1u << lut_count) - 1) || (textures_3d && textures_3d != 1))
      return std::nullopt;
   if (stage == Stage::Compute && threads != std::array<uint32_t, 3>{p.ThreadGroupSize(), p.ThreadGroupSize(), dimensions == Dimensions::Volume3D ? p.ThreadGroupSize() : 1u})
      return std::nullopt;

   // The separate ACES inner LUT builder does not use these CombineLUT parameters.
   if (uses_modern_parameters && !(reads_lut_inv_max && reads_shaper && reads_inv_lut_size_minus_one))
      return std::nullopt;

   return p;
}

void Initialize(Options& options)
{
   if (!options.enabled || !IsSupportedVersion(options.version) || options.version < 400)
   {
      g_last_mode.store(3, std::memory_order_relaxed);
      Log::Info("UE::CombineLUT: skipped (enabled={}, version={})", options.enabled, options.version);
      return;
   }
   bool lut_size_upgraded = false;
   bool update_every_frame_set = false;
   if (options.version >= 408)
   {
      if (options.version <= 507)
         options.upgrades = Upgrades::FixOutputScale | Upgrades::ExtendLogRange;
#if LUMA_USE_DXP
      if (options.version <= 415)
         options.upgrades = options.upgrades | Upgrades::FixEarlyLog;
#endif
      const auto size = Console::Get<int32_t>(L"r.LUT.Size");
      if (size && *size > 0 && *size <= 256 && Console::Set(L"r.LUT.Size", int32_t(ImprovedLUTSize)))
      {
         options.upgrades = options.upgrades | Upgrades::ImprovePrecision;
         lut_size_upgraded = true;
      }
      if (options.version >= 503)
      {
         if (Console::FindVariable(L"r.LUT.UpdateEveryFrame").kind == Console::ValueKind::Bool)
            update_every_frame_set = Console::Set(L"r.LUT.UpdateEveryFrame", true);
         else
            update_every_frame_set = Console::Set(L"r.LUT.UpdateEveryFrame", int32_t(1));
      }
      options.fallback[0] = RegisterFallback(options, false);
      options.fallback[1] = RegisterFallback(options, true);
   }
   // Register the common set up front. Other dimensions and custom padding are requested on discovery.
   uint32_t registered = 0;
   ForEachPermutation(options.version, [&](const Permutation& p) {
      if (!p.leading_registers)
      {
         RegisterProgram(options, p);
         ++registered;
      }
   });
   g_initialized.store(true, std::memory_order_relaxed);
   Log::Info("UE::CombineLUT: initialized for UE {} (upgrades=0x{:X}, r.LUT.Size={}->{}, r.LUT.UpdateEveryFrame={}, permutations={}, fallback={})",
      options.version, uint32_t(options.upgrades), lut_size_upgraded ? "upgraded" : "unchanged",
      GetLUTSize(options.upgrades), update_every_frame_set ? "on" : "n/a", registered, options.version >= 408);
}

Match Detect(const Options& options, ShaderStage stage, std::span<const uint8_t> code)
{
   if (!options.enabled || !IsSupportedVersion(options.version) || options.version < 400 || code.empty() || (stage != ShaderStage::Pixel && stage != ShaderStage::Compute))
      return {};
   const auto type = stage == ShaderStage::Compute ? Stage::Compute : Stage::Pixel;
   const bool literals = options.version >= 408 && options.version <= 507;
   if (literals && (!(HasTriple(code, 0x3f73cf3e) || HasTriple(code, 0x3f73cf3d)) || !HasTriple(code, 0x3f870a3d)))
      return {};
   const auto layout = options.GetLayout();
   bool modified = false;
   auto p = DeterminePermutationFromBytecode(options.version, type, code.data(), code.size(), layout != Layout::Custom, &modified, layout);
   return {literals || modified || p.has_value(), p};
}

void Track(State& state, const Options& options, uint32_t hash, Match match)
{
   if (!match.builder)
      return;
   if (match.permutation)
      match.program = RegisterProgram(options, *match.permutation);
   bool inserted = false;
   bool warn_non_stock = false;
   {
      std::scoped_lock lock(state.mutex);
      inserted = state.builders.emplace(hash, match).second;
      if (!match.permutation && !state.warned)
      {
         state.warned = true;
         warn_non_stock = true;
      }
   }
   if (inserted)
   {
      g_tracked_builders.fetch_add(1, std::memory_order_relaxed);
      if (match.permutation)
      {
         if (!g_logged_direct_builder.exchange(true, std::memory_order_relaxed))
            Log::Info("UE::CombineLUT: tracked stock LUT builder 0x{:08X} ({}, {}x)",
               hash, match.permutation->dimensions == Dimensions::Unwrapped2D ? "2D" : "3D", GetLUTSize(options.upgrades));
      }
      else
         g_non_stock_builders.fetch_add(1, std::memory_order_relaxed);
   }
   if (warn_non_stock)
   {
      Log::Warning("UE::CombineLUT: non-stock LUT layout at 0x{:08X}, using the legacy HDR conversion", hash);
      Notifications::Post(Notifications::Kind::Warning, "Custom Unreal LUT layout detected. Using legacy HDR.");
   }
}

Game::DrawResult CaptureDraw(State& state, const Options& options, const Call& call)
{
   std::scoped_lock lock(state.mutex);
   auto it = state.builders.find(call.hashes[size_t(call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel)]);
   if (it == state.builders.end())
      return Game::DrawResult::None;
   const auto& p = it->second.permutation;
   if (IsGradingOnlyLegacyVersion(options.version))
      return p ? ReplacePixelShader(call, it->second.program) : Game::DrawResult::None;
   ComPtr<ID3D11Resource> source;
   if (call.dispatch)
   {
      ComPtr<ID3D11UnorderedAccessView> output;
      call.context->CSGetUnorderedAccessViews(0, 1, &output);
      if (output)
         output->GetResource(&source);
   }
   else
   {
      ComPtr<ID3D11RenderTargetView> output;
      call.context->OMGetRenderTargets(1, &output, nullptr);
      if (output)
         output->GetResource(&source);
   }
   UINT n = 0;
   bool flat = false;
   if (!source || !Describe(source.Get(), flat, n))
      return Game::DrawResult::None;
   auto found = std::ranges::find_if(state.captures, [&](const auto& c) { return c->source == source; });
   if (found == state.captures.end())
   {
      if (state.captures.size() >= 8)
         state.captures.erase(state.captures.begin());
      found = state.captures.insert(state.captures.end(), std::make_shared<Capture>());
   }
   auto& capture = **found;
   capture.source = source;
   capture.flat = flat;
   capture.size = IsShaderLUTSizeVariable(options.version) ? n : GetLUTSize(options.upgrades);
   capture.program = p && flat == (p->dimensions == Dimensions::Unwrapped2D) && Snapshot(call, capture) ? it->second.program : 0;
   capture.pending_rebuild = true;
   // Keep the game's LUT valid for other readers, pending compilation and legacy conversion.
   return Game::DrawResult::None;
}

Game::DrawResult CaptureDraw(State& state, const Options& options, const Game::D3D12::Call& call)
{
   if (IsGradingOnlyLegacyVersion(options.version) || !call.command_list || call.command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
      return Game::DrawResult::None;
   std::scoped_lock lock(state.mutex);
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   auto it = state.builders.find(call.hashes[size_t(stage)]);
   if (it == state.builders.end())
      return Game::DrawResult::None;
   const auto& p = it->second.permutation;
   const ComPtr<ID3D12Resource> source = call.dispatch ? Resources::Database::D3D12::FindBoundUAV(call.command_list, ShaderStage::Compute, 0)
                                                       : Resources::Database::D3D12::FindBoundRTV(call.command_list, 0);
   UINT n = 0;
   bool flat = false;
   if (!source || !DescribeD3D12(source.Get(), flat, n))
      return Game::DrawResult::None;
   auto found = std::ranges::find_if(state.captures_d3d12, [&](const auto& c) { return c->source == source.Get(); });
   if (found == state.captures_d3d12.end())
   {
      uint8_t slot_id = uint8_t(state.captures_d3d12.size());
      if (state.captures_d3d12.size() >= 8)
      {
         slot_id = state.captures_d3d12.front()->slot_id;
         state.captures_d3d12.erase(state.captures_d3d12.begin());
      }
      auto created = std::make_shared<CaptureD3D12>();
      created->slot_id = slot_id;
      created->lut_key = COMBINED_LUT ^ (uint64_t(slot_id + 1) * 0x9E3779B97F4A7C15ull);
      found = state.captures_d3d12.insert(state.captures_d3d12.end(), std::move(created));
   }
   auto& capture = **found;
   capture.source = source.Get();
   capture.flat = flat;
   capture.size = IsShaderLUTSizeVariable(options.version) ? n : GetLUTSize(options.upgrades);
   capture.program = p && flat == (p->dimensions == Dimensions::Unwrapped2D) && SnapshotD3D12(call, capture) ? it->second.program : 0;
   capture.pending_rebuild = true;
   return Game::DrawResult::None;
}

bool Bind(State& state, const Options& options, const Call& call)
{
   std::scoped_lock lock(state.mutex);
   auto* context = call.context;
   for (UINT slot = 0; slot < 16; ++slot)
   {
      ComPtr<ID3D11ShaderResourceView> input;
      if (call.dispatch)
         context->CSGetShaderResources(slot, 1, &input);
      else
         context->PSGetShaderResources(slot, 1, &input);
      if (!input)
         continue;
      ComPtr<ID3D11Resource> resource;
      input->GetResource(&resource);
      const auto found = std::ranges::find_if(state.captures, [&](const auto& c) { return c->source == resource; });
      if (found == state.captures.end())
         continue;
      auto& capture = **found;
      if (!capture.output && !Allocate(call.device, capture))
         return false;
      const uint64_t generation = g_rebuild_generation.load(std::memory_order_acquire);
      if (generation != state.seen_rebuild_generation)
      {
         state.seen_rebuild_generation = generation;
         state.pending_rebuild = true;
      }
      const bool force_legacy = Display::DisplayMode::IsHdr() && (options.use_legacy_hdr || g_use_legacy_hdr.load(std::memory_order_relaxed));
      const bool want_direct = !force_legacy && capture.program != 0;
      const uint8_t target_mode = want_direct ? 1 : 2;
      const bool needs_rebuild = !want_direct || capture.pending_rebuild || state.pending_rebuild || capture.built_mode != target_mode;
      bool direct = want_direct;
      if (needs_rebuild)
      {
         Draw::D3D11::StateStack saved{.mask = Draw::COMPUTE};
         Draw::D3D11::Save(context, saved);
         direct = want_direct && BindShader(call, capture.program, ShaderStage::Compute);
         if (direct)
         {
            for (UINT i = 0; i < capture.buffers.size(); ++i)
               context->CSSetConstantBuffers(i, 1, capture.buffers[i].GetAddressOf());
            for (UINT i = 0; i < capture.textures.size(); ++i)
            {
               context->CSSetShaderResources(i, 1, capture.textures[i].GetAddressOf());
               context->CSSetSamplers(i, 1, capture.samplers[i].GetAddressOf());
            }
         }
         else
         {
            if (!options.fallback[capture.flat] || !BindShader(call, options.fallback[capture.flat], ShaderStage::Compute))
            {
               Draw::D3D11::Restore(context, saved);
               return false;
            }
            ID3D11SamplerState* sampler = Resources::Database::GetSampler(call.device, Resources::Bindings::StaticSampler::LinearClamp);
            if (!sampler)
            {
               Draw::D3D11::Restore(context, saved);
               return false;
            }
            context->CSSetShaderResources(0, 1, input.GetAddressOf());
            context->CSSetSamplers(0, 1, &sampler);
         }
         context->CSSetUnorderedAccessViews(0, 1, capture.output.GetAddressOf(), nullptr);
         const UINT group = direct ? 4 : 8;
         const UINT groups = (capture.size + group - 1) / group;
         context->Dispatch(capture.flat ? (capture.size * capture.size + group - 1) / group : groups, groups, capture.flat ? 1 : groups);
         Draw::D3D11::Restore(context, saved);
         capture.pending_rebuild = false;
         capture.built_mode = direct ? 1 : 2;
         state.pending_rebuild = false;
         ++state.rebuild_count;
         g_rebuild_count.fetch_add(1, std::memory_order_relaxed);
      }
      if (call.dispatch)
         context->CSSetShaderResources(slot, 1, capture.view.GetAddressOf());
      else
         context->PSSetShaderResources(slot, 1, capture.view.GetAddressOf());
      const uint8_t mode = direct ? 1 : 2;
      if (g_last_mode.exchange(mode, std::memory_order_relaxed) != mode)
         Log::Info("UE::CombineLUT: active mode -> {} (size={}, {})", direct ? "Direct" : "LegacyFallback", capture.size, capture.flat ? "2D" : "3D");
      return true;
   }
   return false;
}

bool Bind(State& state, const Options& options, const Game::D3D12::Call& call, bool tag_only)
{
   if (!call.command_list || call.command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !call.device)
      return false;
   ID3D12GraphicsCommandList* const list = call.command_list;
   ID3D12DescriptorHeap* const heap = Resources::Database::D3D12::GetBoundHeap(list);
   if (!heap)
      return false;
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   const Shaders::Database::D3D12::Pipeline* const tracked = Shaders::Variants::D3D12::GetBoundPipeline(list).tracked;
   const Shaders::Database::Shader* const shader = tracked ? tracked->shaders[size_t(stage)] : nullptr;
   constexpr D3D12_RESOURCE_STATES READ_STATE = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
   std::scoped_lock lock(state.mutex);
   for (UINT slot = 0; slot < 16; ++slot)
   {
      if (shader && !shader->declared.HasSRV(slot))
         continue;
      const auto input = Resources::Database::D3D12::FindBoundSRV(list, stage, slot);
      if (!input || !input->resource)
         continue;
      const auto found = std::ranges::find_if(state.captures_d3d12, [&](const auto& c) { return c->source == input->resource.Get(); });
      if (found == state.captures_d3d12.end())
         continue;
      auto& capture = **found;
      const uint32_t lut_width = capture.flat ? capture.size * capture.size : capture.size;
      const uint32_t lut_height = capture.size;
      const uint16_t lut_depth = uint16_t(capture.flat ? 1 : capture.size);
      const auto lut = Resources::Allocator::D3D12::Acquire(call.device, capture.lut_key,
         {.name = COMBINED_LUT_NAME,
            .width = lut_width,
            .height = lut_height,
            .depth = lut_depth,
            .format = DXGI_FORMAT_R16G16B16A16_FLOAT,
            .usage = Resources::Allocator::Usage::ShaderRead | Resources::Allocator::Usage::UnorderedAccess},
         D3D12_RESOURCE_STATE_COMMON);
      if (!lut || !lut->resource || !lut->srv.ptr || !lut->uav.ptr)
         return false;
      const uint64_t generation = g_rebuild_generation.load(std::memory_order_acquire);
      if (generation != state.seen_rebuild_generation)
      {
         state.seen_rebuild_generation = generation;
         state.pending_rebuild = true;
      }
      const bool force_legacy = Display::DisplayMode::IsHdr() && (options.use_legacy_hdr || g_use_legacy_hdr.load(std::memory_order_relaxed));
      const bool want_direct = !force_legacy && capture.program != 0;
      const uint8_t target_mode = want_direct ? 1 : 2;
      const bool needs_rebuild = lut->created || !want_direct || capture.pending_rebuild || state.pending_rebuild || capture.built_mode != target_mode;
      bool direct = want_direct;
      if (needs_rebuild)
      {
         LutComputeCache* const cache = Hooks::Lifetime::GetOrCreateStateCached<LutComputeCache>(call.device);
         if (!cache)
            return false;
         ID3D12RootSignature* root = nullptr;
         D3D12_GPU_VIRTUAL_ADDRESS dummy_cbv_address = 0;
         {
            std::scoped_lock cache_lock(cache->mutex);
            if (cache->released)
               return false;
            root = GetLutRootSignature(call.device, *cache);
            dummy_cbv_address = cache->dummy_cbv_address;
         }
         if (!root)
            return false;
         std::shared_ptr<CachedLutPso> cached = want_direct ? GetLutPso(call.device, *cache, root, capture.program) : nullptr;
         direct = cached != nullptr;
         if (!direct)
         {
            if (!options.fallback[capture.flat])
               return false;
            cached = GetLutPso(call.device, *cache, root, options.fallback[capture.flat]);
            if (!cached)
               return false;
         }
         auto* const pso = static_cast<ID3D12PipelineState*>(Hooks::Lifetime::D3D12::Reference(list, cached->pso));
         const auto retained = Resources::Allocator::D3D12::ReferenceWithState(list, call.device, capture.lut_key, lut->resource);
         if (!pso || !retained || !retained->resource)
            return false;
         if (direct)
         {
            bool has_upload_cbv = false;
            for (UINT i = 0; i < capture.buffers.size(); ++i)
            {
               if (!capture.buffer_addresses[i])
                  continue;
               if (capture.buffer_upload[i])
                  has_upload_cbv = true;
               else
                  Hooks::Lifetime::D3D12::Reference(list, capture.buffers[i]);
            }
            if (has_upload_cbv)
               Hooks::Lifetime::D3D12::Reference(list, cache->cbv_ring);
         }
         const auto range = Resources::HeapTail::D3D12::AllocateRing(list, heap, 6);
         if (!range)
            return false;
         D3D12_SHADER_RESOURCE_VIEW_DESC null_srv = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
         null_srv.Texture2D.MipLevels = 1;
         {
            Hooks::Scope::Guard scope;
            for (UINT i = 0; i < 5; ++i)
            {
               const D3D12_CPU_DESCRIPTOR_HANDLE dst = {range->cpu.ptr + SIZE_T(i) * range->increment};
               if (direct && capture.textures[i])
                  call.device->CreateShaderResourceView(capture.textures[i].Get(), capture.texture_descs[i] ? &*capture.texture_descs[i] : nullptr, dst);
               else if (!direct && i == 0)
                  call.device->CreateShaderResourceView(input->resource.Get(), input->desc ? &*input->desc : nullptr, dst);
               else
                  call.device->CreateShaderResourceView(nullptr, &null_srv, dst);
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE uav_dst = {range->cpu.ptr + SIZE_T(5) * range->increment};
            call.device->CopyDescriptorsSimple(1, uav_dst, lut->uav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            list->SetComputeRootSignature(root);
         }
         Resources::Database::D3D12::SetPassRootSignature(list, true, root);
         if (!Resources::Database::D3D12::BindRequested(list, true, cached->entries))
         {
            Resources::Database::D3D12::RestoreListState(list);
            Shaders::Variants::D3D12::RestorePipeline(list);
            return false;
         }
         {
            Hooks::Scope::Guard scope;
            if (retained->state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            {
               const D3D12_RESOURCE_BARRIER to_uav = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                  .Transition = {retained->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, retained->state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS}};
               list->ResourceBarrier(1, &to_uav);
            }
            for (UINT i = 0; i < 3; ++i)
               list->SetComputeRootConstantBufferView(i, (direct && capture.buffer_addresses[i]) ? capture.buffer_addresses[i] : dummy_cbv_address);
            list->SetComputeRootDescriptorTable(3, range->gpu);
            list->SetComputeRootDescriptorTable(4, {range->gpu.ptr + UINT64(5) * range->increment});
            list->SetPipelineState(pso);
            const UINT group = direct ? 4 : 8;
            const UINT groups = (capture.size + group - 1) / group;
            list->Dispatch(capture.flat ? (capture.size * capture.size + group - 1) / group : groups, groups, capture.flat ? 1 : groups);
            const D3D12_RESOURCE_BARRIER to_read = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
               .Transition = {retained->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, READ_STATE}};
            list->ResourceBarrier(1, &to_read);
         }
         Resources::Allocator::D3D12::SetState(call.device, capture.lut_key, READ_STATE, retained->resource);
         Resources::Database::D3D12::RestoreListState(list);
         Shaders::Variants::D3D12::RestorePipeline(list);
         capture.pending_rebuild = false;
         capture.built_mode = direct ? 1 : 2;
         state.pending_rebuild = false;
         ++state.rebuild_count;
         g_rebuild_count.fetch_add(1, std::memory_order_relaxed);
      }
      const auto retained = Resources::Allocator::D3D12::ReferenceWithState(list, call.device, capture.lut_key, lut->resource);
      if (!retained || !retained->resource)
         return false;
      Resources::Database::TagResource(list, COMBINED_LUT, retained->resource, READ_STATE, Resources::Database::Tag::Reference);
      if (!tag_only && !Resources::Database::D3D12::OverrideBoundSRV(list, stage, slot, lut->srv))
         return false;
      const uint8_t mode = direct ? 1 : 2;
      if (g_last_mode.exchange(mode, std::memory_order_relaxed) != mode)
         Log::Info("UE::CombineLUT: active mode -> {} (size={}, {}, D3D12, {})",
            direct ? "Direct" : "LegacyFallback", capture.size, capture.flat ? "2D" : "3D", tag_only ? "space100" : "override");
      return true;
   }
   return false;
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   if (LutComputeCache* cache = device ? Hooks::Lifetime::GetState<LutComputeCache>(device) : nullptr)
   {
      std::scoped_lock lock(cache->mutex);
      cache->released = true;
      cache->psos.clear();
      cache->dummy_cbv.Reset();
      cache->dummy_cbv_address = 0;
      Hooks::Lifetime::D3D12::Replace(cache->cbv_ring, nullptr);
      cache->cbv_ring_mapped = nullptr;
      cache->cbv_ring_base = 0;
      cache->cbv_ring_offset = 0;
      cache->root_signature.Reset();
      cache->root_failed = false;
   }
}

void OnPresent(const Options& options, bool enabled)
{
   if (!options.enabled || options.version < 408)
      return;
   if (HasUpgrade(options.upgrades, Upgrades::ImprovePrecision))
   {
      const int32_t target = enabled ? int32_t(GetLUTSize(options.upgrades)) : int32_t(OriginalLUTSize);
      const auto current = Console::Get<int32_t>(L"r.LUT.Size");
      if (current && *current != target)
         Console::Set(L"r.LUT.Size", target);
   }
   if (enabled && options.version >= 503)
   {
      if (Console::FindVariable(L"r.LUT.UpdateEveryFrame").kind == Console::ValueKind::Bool)
      {
         const auto current = Console::Get<bool>(L"r.LUT.UpdateEveryFrame");
         if (current && !*current)
            Console::Set(L"r.LUT.UpdateEveryFrame", true);
      }
      else
      {
         const auto current = Console::Get<int32_t>(L"r.LUT.UpdateEveryFrame");
         if (current && *current == 0)
            Console::Set(L"r.LUT.UpdateEveryFrame", int32_t(1));
      }
   }
}

void RequestRebuild()
{
   g_rebuild_generation.fetch_add(1, std::memory_order_release);
}

void SetUseLegacyHDR(bool enabled)
{
   if (g_use_legacy_hdr.exchange(enabled, std::memory_order_relaxed) != enabled)
      Log::Info("UE::CombineLUT: UseLegacyHDR -> {}", enabled);
   RequestRebuild();
}

bool IsUsingLegacyHDR()
{
   return g_use_legacy_hdr.load(std::memory_order_relaxed);
}

std::string GetStatus()
{
   const uint32_t builders = g_tracked_builders.load(std::memory_order_relaxed);
   const uint32_t non_stock = g_non_stock_builders.load(std::memory_order_relaxed);
   const uint64_t rebuilds = g_rebuild_count.load(std::memory_order_relaxed);
   const uint8_t mode = g_last_mode.load(std::memory_order_relaxed);
   if (mode == 3)
      return "Disabled";
   const char* mode_name = mode == 1 ? "Direct" : (mode == 2 ? "Legacy" : (g_initialized.load(std::memory_order_relaxed) ? "Ready" : "Waiting"));
   return std::format("{} (builders={}, non_stock={}, rebuilds={})", mode_name, builders, non_stock, rebuilds);
}
} // namespace CombineLUT
} // namespace UE
} // namespace Engine
} // namespace Luma
