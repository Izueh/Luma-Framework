#pragma once

#include <bit>

#include "camera_capture.h"

// The screen space reflections' compute passes share one layout of constants: the game binds each of them 80 rows of its big dynamic
// buffers (b0, D3D11.1), with the same values (the ray generation, the resolve and the temporal filter, as read in game). To change one, a pass is
// dispatched with a patched copy of its rows from our own buffer, and the game's binding is put back after it.
namespace SsrConstants
{
   constexpr UINT kRows = 80; // As the game binds them (the shaders declare up to 72)

   using Rows = uint32_t[kRows][4];
   using Row = uint32_t[4];

   // A compute shader's b0 as the game bound it: a window of one of its big dynamic buffers
   struct GameBinding
   {
      ComPtr<ID3D11Buffer> buffer;
      UINT first_constant = 0;
      UINT constant_count = 0;
   };

   inline GameBinding GetGameBinding(ID3D11DeviceContext1* context)
   {
      GameBinding binding;
      context->CSGetConstantBuffers1(0, 1, binding.buffer.put(), &binding.first_constant, &binding.constant_count);
      return binding;
   }

   // From where the game uploaded them this frame. False if they weren't mapped or don't fit.
   inline bool Read(CameraCapture& capture, const GameBinding& binding, void* out, size_t size)
   {
      if (!binding.buffer)
         return false;
      const CameraCapture::Binding mapped = {.buffer = binding.buffer.get(), .offset = uint64_t(binding.first_constant) * CameraCapture::kConstantSize};
      return capture.ReadMapped(mapped, out, size);
   }

   // The block grid is in row 45 (z, w) and again in row 46 (x, y: the last block; z, w: as floats). A copy where they don't agree isn't
   // this dispatch's.
   inline bool IsBlockGridConsistent(const Rows& rows)
   {
      const uint32_t width = rows[45][2];
      const uint32_t height = rows[45][3];
      if (width == 0 || height == 0 || rows[46][0] != width - 1 || rows[46][1] != height - 1)
         return false;
      return std::bit_cast<float>(rows[46][2]) == float(width) && std::bit_cast<float>(rows[46][3]) == float(height);
   }

   // All 80 rows of the dispatch's constants, checked. False if they can't be read or aren't the SSR layout.
   inline bool ReadRows(CameraCapture& capture, const GameBinding& binding, Rows& rows)
   {
      return binding.constant_count >= kRows && Read(capture, binding, rows, sizeof(Rows)) && IsBlockGridConsistent(rows);
   }

   // Into one of our buffers, made at its first upload. False if it can't be made or written.
   inline bool Upload(ID3D11DeviceContext* context, ComPtr<ID3D11Buffer>& buffer, const void* data, UINT size)
   {
      if (!buffer)
      {
         ComPtr<ID3D11Device> device;
         context->GetDevice(device.put());
         const D3D11_BUFFER_DESC desc = {size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
         if (FAILED(device->CreateBuffer(&desc, nullptr, buffer.put())))
            return false;
      }
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(context->Map(buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         return false;
      std::memcpy(mapped.pData, data, size);
      context->Unmap(buffer.get(), 0);
      return true;
   }

   // The game's dispatch with our constants in b0, then its own put back
   inline void DispatchWith(ID3D11DeviceContext1* context, ID3D11Buffer* ours, const GameBinding& games, const std::function<void()>& draw)
   {
      context->CSSetConstantBuffers(0, 1, &ours);
      draw();
      ID3D11Buffer* const game_buffer = games.buffer.get();
      context->CSSetConstantBuffers1(0, 1, &game_buffer, &games.first_constant, &games.constant_count);
   }

   // A float row field, as the shaders read it
   inline float GetFloat(const uint32_t& field)
   {
      return std::bit_cast<float>(field);
   }

   inline void SetFloat(uint32_t& field, float value)
   {
      field = std::bit_cast<uint32_t>(value);
   }
} // namespace SsrConstants
