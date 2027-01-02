#include "Engine/UE/ViewBuffer.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <d3d11.h>
#include <wrl/client.h>

namespace Luma {
namespace {

// Types
using Microsoft::WRL::ComPtr;

struct Member
{
   const wchar_t* name;
   const wchar_t* type;
   uint32_t line;
   uint32_t offset;
   uint64_t padding[2];
};

struct Metadata
{
   const wchar_t* struct_name;
   const wchar_t* variable_name;
   uint32_t size;
   uint32_t padding;
   const Member* members;
   int32_t member_count;
   int32_t member_capacity;
   uint64_t tail[16];
};

struct ViewConstants
{
   float view_to_clip[16];
   float view_to_clip_no_aa[16];
   float clip_to_prev_clip[16];
   float translated_world_to_view[16];
   float world_camera_origin[4];
   float view_forward[4];
   float view_size[4];
   float buffer_size[4];
   float camera_cut[4];
   float padding[80];
};

// Constants
constexpr uint32_t SHADER_HASH = 0x12345678;
constexpr UINT VIEW_SLOT = 3;
constexpr UINT STALE_SLOT = 1;

// State
// Laid out as FShaderParametersMetadata, in the image's data for Install to find
#define FILLER                                             \
   {                                                       \
      L"Filler", nullptr, 0, sizeof(ViewConstants) - 4, {} \
   }
Member g_members[] = {
   {L"ViewToClip", nullptr, 0, offsetof(ViewConstants, view_to_clip), {}},
   {L"ViewToClipNoAA", nullptr, 0, offsetof(ViewConstants, view_to_clip_no_aa), {}},
   {L"ClipToPrevClip", nullptr, 0, offsetof(ViewConstants, clip_to_prev_clip), {}},
   {L"TranslatedWorldToView", nullptr, 0, offsetof(ViewConstants, translated_world_to_view), {}},
   {L"WorldCameraOrigin", nullptr, 0, offsetof(ViewConstants, world_camera_origin), {}},
   {L"ViewForward", nullptr, 0, offsetof(ViewConstants, view_forward), {}},
   {L"ViewSizeAndInvSize", nullptr, 0, offsetof(ViewConstants, view_size), {}},
   {L"BufferSizeAndInvSize", nullptr, 0, offsetof(ViewConstants, buffer_size), {}},
   {L"CameraCut", nullptr, 0, offsetof(ViewConstants, camera_cut), {}},
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
   FILLER,
};
#undef FILLER
Metadata g_metadata = {L"FViewUniformShaderParameters", L"View", sizeof(ViewConstants), 0, g_members, int32_t(std::size(g_members)), int32_t(std::size(g_members)), {}};
Shaders::Database::Shader* g_shader = nullptr;
std::array<const ViewConstants*, 14> g_d3d12_bound{};

// Helpers
ViewConstants MakeView(uint32_t width, uint32_t height, float jitter, float camera_x)
{
   ViewConstants view{};
   const auto set_size = [](float (&row)[4], uint32_t x, uint32_t y) {
      row[0] = float(x);
      row[1] = float(y);
      row[2] = 1.f / x;
      row[3] = 1.f / y;
   };
   view.view_to_clip[0] = 1.f;
   view.view_to_clip[5] = 16.f / 9.f;
   view.view_to_clip[11] = 1.f;
   view.view_to_clip[14] = 10.f;
   std::memcpy(view.view_to_clip_no_aa, view.view_to_clip, sizeof(view.view_to_clip));
   view.view_to_clip[8] = jitter;
   for (int i = 0; i < 4; ++i)
      view.clip_to_prev_clip[i * 5] = view.translated_world_to_view[i * 5] = 1.f;
   view.world_camera_origin[0] = camera_x;
   view.view_forward[0] = 1.f;
   set_size(view.view_size, width, height);
   set_size(view.buffer_size, width, height);
   return view;
}

bool Matches(const std::optional<Engine::UE::ViewBuffer::View>& view, uint32_t width, uint32_t height, float jitter)
{
   return view && view->size.x == width && view->size.y == height && view->buffer_size.x == width && std::abs(view->jitter.x - jitter) < 1e-6f && view->camera.has_matrices;
}
} // namespace

namespace Shaders {
namespace Database {

Shader* Find(uint32_t hash)
{
   return hash == SHADER_HASH ? g_shader : nullptr;
}
} // namespace Database
} // namespace Shaders

namespace Resources {
namespace Database {

std::optional<D3D12::BoundCBuffer> D3D12::FindBoundCBuffer(ID3D12GraphicsCommandList*, ShaderStage, UINT slot)
{
   if (!g_d3d12_bound[slot])
      return std::nullopt;
   return BoundCBuffer{.size = sizeof(ViewConstants), .mapped = reinterpret_cast<const std::byte*>(g_d3d12_bound[slot])};
}
} // namespace Database
} // namespace Resources
} // namespace Luma

int TestViewBuffer()
{
   using namespace Luma;
   using namespace Luma::Engine::UE;
   const uint2 output{3840, 2160};
   if (g_metadata.member_count < 25 || !ViewBuffer::Install())
      return 10;

   Shaders::Database::Shader shader{};
   shader.declared.found = true;
   shader.declared.cbvs.set(VIEW_SLOT);
   g_shader = &shader;

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)))
      return 11;
   const D3D11_BUFFER_DESC desc{.ByteWidth = 1024, .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE};
   const auto create = [&](const ViewConstants* initial) {
      ComPtr<ID3D11Buffer> buffer;
      const D3D11_SUBRESOURCE_DATA data{.pSysMem = initial};
      if (SUCCEEDED(device->CreateBuffer(&desc, initial ? &data : nullptr, &buffer)))
         ViewBuffer::OnInitBuffer(device.Get(), desc, initial ? &data : nullptr, buffer.Get());
      return buffer;
   };
   const auto write = [&](ID3D11Buffer* buffer, const ViewConstants& contents) {
      D3D11_MAPPED_SUBRESOURCE mapped{};
      if (FAILED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         return;
      ViewBuffer::OnMap(context.Get(), buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, mapped);
      std::memcpy(mapped.pData, &contents, sizeof(contents));
      ViewBuffer::OnUnmap(context.Get(), buffer, 0);
      context->Unmap(buffer, 0);
   };
   const auto resolve = [&](const ViewBuffer::State& state, ID3D11Buffer* buffer, ShaderStage stage = ShaderStage::Pixel) {
      if (stage == ShaderStage::Compute)
         context->CSSetConstantBuffers(VIEW_SLOT, 1, &buffer);
      else
         context->PSSetConstantBuffers(VIEW_SLOT, 1, &buffer);
      return ViewBuffer::Resolve(state, context.Get(), stage, SHADER_HASH, output);
   };

   ViewBuffer::State state;
   const ViewConstants first = MakeView(3840, 2160, 0.0001f, 0.f);
   const ViewConstants second = MakeView(1920, 1080, -0.0002f, 10.f);
   const ViewConstants third = MakeView(2560, 1440, 0.0003f, 10000.f);
   const ComPtr<ID3D11Buffer> buffers[] = {create(nullptr), create(nullptr), create(&third)};
   if (!buffers[0] || !buffers[1] || !buffers[2])
      return 12;
   if (resolve(state, buffers[0].Get()))
      return 13;

   // The next frames' Views are already written when the first's pass draws
   write(buffers[0].Get(), first);
   write(buffers[1].Get(), second);
   context->PSSetConstantBuffers(STALE_SLOT, 1, buffers[1].GetAddressOf());
   auto view = resolve(state, buffers[0].Get());
   if (!Matches(view, 3840, 2160, 0.0001f) || !view->camera.camera_cut)
      return 14;
   state.current = *view;
   ViewBuffer::Present(state);
   view = resolve(state, buffers[1].Get(), ShaderStage::Compute);
   if (!Matches(view, 1920, 1080, -0.0002f) || view->camera.camera_cut)
      return 15;
   state.current = *view;
   ViewBuffer::Present(state);
   view = resolve(state, buffers[2].Get());
   if (!Matches(view, 2560, 1440, 0.0003f) || !view->camera.camera_cut)
      return 16;

   // Two passes in a frame, a pooled buffer written again, then with something that isn't a View
   if (!Matches(resolve(state, buffers[1].Get()), 1920, 1080, -0.0002f) || !Matches(resolve(state, buffers[0].Get()), 3840, 2160, 0.0001f))
      return 17;
   write(buffers[0].Get(), second);
   if (!Matches(resolve(state, buffers[0].Get()), 1920, 1080, -0.0002f))
      return 18;
   write(buffers[0].Get(), ViewConstants{});
   if (resolve(state, buffers[0].Get()) || resolve(state, nullptr))
      return 19;

   ViewConstants flagged = second;
   flagged.camera_cut[0] = 1.f;
   for (const ViewConstants* bound : {&first, &second, &third})
   {
      g_d3d12_bound = {};
      g_d3d12_bound[VIEW_SLOT] = bound;
      if (!Matches(ViewBuffer::Resolve(state, static_cast<ID3D12GraphicsCommandList*>(nullptr), ShaderStage::Compute, SHADER_HASH, output), uint32_t(bound->view_size[0]),
             uint32_t(bound->view_size[1]), bound->view_to_clip[8]))
         return 20;
   }
   g_d3d12_bound[VIEW_SLOT] = &flagged;
   view = ViewBuffer::Resolve(state, static_cast<ID3D12GraphicsCommandList*>(nullptr), ShaderStage::Compute, SHADER_HASH, output);
   if (!view || !view->camera.camera_cut)
      return 21;
   g_d3d12_bound = {};
   if (ViewBuffer::Resolve(state, static_cast<ID3D12GraphicsCommandList*>(nullptr), ShaderStage::Compute, SHADER_HASH, output))
      return 22;
   std::puts("ViewBuffer returns the bound View on D3D11 and D3D12 with later frames already written");
   return 0;
}
