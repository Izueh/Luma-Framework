#include "Engine/UE/ViewBuffer.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <span>

namespace Luma {
namespace Engine {
namespace UE {
namespace ViewBuffer {
namespace {

// Types
using Math::float4;

// State
std::atomic<bool> g_resolved = false;
std::atomic<uint32_t> g_bytes = 0;
std::atomic<int32_t> g_clip_index = -1;
std::atomic<uint32_t> g_width = 0;
std::atomic<uint32_t> g_height = 0;

// Helpers

bool IsSize(const float4& v)
{
   return v.x > 32 && v.y > 32 && v.x <= 16384 && v.y <= 16384 &&
      v.x == std::floor(v.x) && v.y == std::floor(v.y) &&
      std::abs(v.x * v.z - 1.f) < 1e-4f && std::abs(v.y * v.w - 1.f) < 1e-4f;
}

std::optional<View> Extract(std::span<const float4> rows, const Layout& layout)
{
   if (layout.clip_to_prev < 0 || size_t(layout.clip_to_prev) + 4 > rows.size() ||
      (layout.jitter >= 0 && size_t(layout.jitter) >= rows.size())) return {};
   for (size_t i = layout.view_size < 0 ? 0 : size_t(layout.view_size); i < rows.size(); ++i)
   {
      if (layout.view_size >= 0 && i != size_t(layout.view_size)) break;
      const auto v = rows[i];
      if (!IsSize(v)) continue;
      for (size_t j = layout.view_to_clip < 0 ? 0 : size_t(layout.view_to_clip); j + 4 <= rows.size(); ++j)
      {
         if (layout.view_to_clip >= 0 ? j != size_t(layout.view_to_clip) : j + 4 > i) break;
         const auto a = rows[j], b = rows[j + 1], c = rows[j + 2], d = rows[j + 3];
         if (!(a.x > 0 && b.y > 0 && std::abs(a.y) + std::abs(a.z) + std::abs(a.w) + std::abs(b.x) + std::abs(b.z) + std::abs(b.w) + std::abs(d.x) + std::abs(d.y) + std::abs(d.w) < 0.001f && std::abs(c.w) >= 0.95f)) continue;
         View view;
         view.size = {UINT(v.x), UINT(v.y)};
         const auto jitter = layout.jitter >= 0 ? rows[layout.jitter] : c;
         if (!(std::abs(jitter.x) <= v.z * 1.01f && std::abs(jitter.y) <= v.w * 1.01f)) continue;
         if (!jitter.x && !jitter.y && layout.view_to_clip < 0) continue;
         view.jitter = {jitter.x, jitter.y};
         auto& camera = view.camera;
         camera.jitter_pixels = {jitter.x * v.x * 0.5f, -jitter.y * v.y * 0.5f};
         camera.vert_fov = 2.f * std::atan(1.f / b.y);
         // Solve z/w = 1 and 0 for reversed Z, converting Unreal centimeters to meters.
         camera.near_plane = (d.w - d.z) / (c.z - c.w) * 0.01f;
         // Infinite projections have no finite far clip.
         camera.far_plane = c.z != 0.f ? (-d.z / c.z * 0.01f) : FLT_MAX;
         if (!(camera.near_plane > 0.f && camera.far_plane > camera.near_plane && std::isfinite(camera.far_plane))) continue;
         view.clip_index = layout.clip_to_prev;
         std::memcpy(view.clip_to_prev.data(), rows.data() + layout.clip_to_prev, sizeof(view.clip_to_prev));
         return view;
      }
   }
   return {};
}

bool ValidateAndPublish(const State& state, uint32_t byte_width, const View& view, uint2 output)
{
   const auto size = view.size;
   if (std::abs(float(size.x) * output.y / (float(size.y) * output.x) - 1.f) > 0.025f) return false;
   g_bytes.store(byte_width, std::memory_order_relaxed);
   g_clip_index.store(state.layout.clip_to_prev, std::memory_order_relaxed);
   g_width.store(size.x, std::memory_order_relaxed);
   g_height.store(size.y, std::memory_order_relaxed);
   if (!g_resolved.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::ViewBuffer: resolved per-view cbuffer ({} bytes, clip_to_prev={}, render={}x{})",
         byte_width, state.layout.clip_to_prev, size.x, size.y);
   return true;
}
} // namespace

void PostMap(State& state, ID3D11Resource* buffer, D3D11_MAP type, const void* data)
{
   if (!data || (type != D3D11_MAP_WRITE && type != D3D11_MAP_WRITE_DISCARD && type != D3D11_MAP_WRITE_NO_OVERWRITE && type != D3D11_MAP_READ_WRITE)) return;
   D3D11_RESOURCE_DIMENSION dim;
   buffer->GetType(&dim);
   if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return;
   D3D11_BUFFER_DESC desc{};
   static_cast<ID3D11Buffer*>(buffer)->GetDesc(&desc);
   if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return;
   std::scoped_lock lock(state.mutex);
   if (desc.ByteWidth == state.layout.bytes) state.mapped[buffer] = data;
}

void PreUnmap(State& state, ID3D11Resource* buffer)
{
   std::scoped_lock lock(state.mutex);
   auto mapping = state.mapped.extract(buffer);
   if (!mapping) return;
   auto view = Extract({static_cast<const float4*>(mapping.mapped()), state.layout.bytes / sizeof(float4)}, state.layout);
   if (view)
      state.views.insert_or_assign(buffer, *view);
   else
      state.views.erase(buffer);
}

std::optional<View> Resolve(State& state, ID3D11Buffer* buffer, int clip_index, uint2 output)
{
   if (!buffer || !output.x || !output.y) return {};
   D3D11_BUFFER_DESC desc{};
   buffer->GetDesc(&desc);
   std::scoped_lock lock(state.mutex);
   if (state.layout.clip_to_prev < 0 && (clip_index < 0 || size_t(clip_index) + 4 > desc.ByteWidth / sizeof(float4))) return {};
   if (!state.layout.bytes) state.layout.bytes = desc.ByteWidth;
   if (state.layout.clip_to_prev < 0) state.layout.clip_to_prev = clip_index;
   // Only the cbuffer actually bound by a verified main TAA pass can publish a camera.
   auto it = state.views.find(buffer);
   if (it == state.views.end() || desc.ByteWidth != state.layout.bytes) return {};
   if (!ValidateAndPublish(state, desc.ByteWidth, it->second, output)) return {};
   return it->second;
}

std::optional<View> Resolve(State& state, ID3D12GraphicsCommandList* command_list, ShaderStage stage, uint32_t slot, uint32_t declared_bytes, int clip_index, uint2 output)
{
   if (!command_list || !output.x || !output.y) return {};
   std::scoped_lock lock(state.mutex);
   const uint32_t target_bytes = state.layout.bytes ? state.layout.bytes : declared_bytes;
   if (target_bytes < sizeof(float4)) return {};
   const int target_clip = state.layout.clip_to_prev >= 0 ? state.layout.clip_to_prev : clip_index;
   if (target_clip < 0 || size_t(target_clip) + 4 > target_bytes / sizeof(float4)) return {};
   state.scratch.resize(target_bytes);
   const size_t read_bytes = Resources::Database::D3D12::ReadBoundCBuffer(command_list, stage, slot, state.scratch, true);
   if (read_bytes < (size_t(target_clip) + 4) * sizeof(float4)) return {};
   Layout layout = state.layout;
   layout.bytes = uint32_t(read_bytes);
   layout.clip_to_prev = target_clip;
   const auto view = Extract({reinterpret_cast<const float4*>(state.scratch.data()), read_bytes / sizeof(float4)}, layout);
   if (!view) return {};
   if (!state.layout.bytes) state.layout.bytes = target_bytes;
   if (state.layout.clip_to_prev < 0) state.layout.clip_to_prev = target_clip;
   if (!ValidateAndPublish(state, state.layout.bytes, *view, output)) return {};
   return view;
}

void Present(State& state)
{
   std::scoped_lock lock(state.mutex);
   state.views.clear();
}

std::string GetStatus()
{
   if (!g_resolved.load(std::memory_order_relaxed))
      return "Waiting";
   return std::format("Resolved ({}B, clip={}, {}x{})",
      g_bytes.load(std::memory_order_relaxed), g_clip_index.load(std::memory_order_relaxed),
      g_width.load(std::memory_order_relaxed), g_height.load(std::memory_order_relaxed));
}
} // namespace ViewBuffer
} // namespace UE
} // namespace Engine
} // namespace Luma
