#pragma once

#include "camera.h"

// The mod's own compute shaders, which core compiles from "native_shaders_definitions", and their dispatches

// Held for the caller and read under core's lock, as core does it: core may recompile its shaders at any time. Null until core compiled
// it, or if it failed.
inline ComPtr<ID3D11ComputeShader> FindComputeShader(const DeviceData& device_data, uint32_t name)
{
   const std::shared_lock lock(s_mutex_shader_objects);
   const auto shader = device_data.native_compute_shaders.find(name);
   if (shader == device_data.native_compute_shaders.end())
      return {};
   return shader->second;
}

// One thread per pixel, in the 8x8 groups every mod shader declares
inline void DispatchPixels(ID3D11DeviceContext* context, RenderSize size)
{
   context->Dispatch((size.width + 7) / 8, (size.height + 7) / 8, 1);
}

// Only "view" bound as a compute output, at "slot": an output the game left bound would unbind the same texture as an input
inline void SetOnlyComputeOutput(ID3D11DeviceContext* context, UINT uav_count, UINT slot, ID3D11UnorderedAccessView* view)
{
   ID3D11UnorderedAccessView* outputs[D3D11_1_UAV_SLOT_COUNT] = {};
   outputs[slot] = view;
   context->CSSetUnorderedAccessViews(0, uav_count, outputs, nullptr);
}
