#pragma once

#include "camera.h"
#include "full_res_path.h"
#include "pre_exposure.h"
#include "taa_resolve.h"

// Writes SR's output into the resolve's output in the game's TAA's range, "Luma_NFSHeat_TaaOutput.hlsl"
constexpr uint32_t kTaaOutputShader = "Heat TAA Output CS"_h;

// What SR did at a resolve
enum class SRResult : uint8_t
{
   Off, // No SR selected, or no resolve
   Drawn,
   // The game's TAA ran instead:
   NoConstants,    // The TAA's constants couldn't be read (no jitter to compensate, SR would shake)
   Unfit,          // The resolve's textures don't fit SR
   NoOutputShader, // A shader that writes the output isn't compiled
   Failed,         // SR failed to draw
};

// An SR type is picked, core hasn't suppressed it, and its instance exists
inline bool IsSRSelected(const DeviceData& device_data)
{
   return device_data.sr_type != SR::Type::None && !device_data.sr_suppressed && device_data.GetSRInstanceData();
}

// The selected SR's jitter phase count, within a sane range for the engine's sequence
inline uint32_t GetSRJitterPhases(const DeviceData& device_data)
{
   const int phases = sr_implementations[device_data.sr_type]->GetJitterPhases(device_data.GetSRInstanceData());
   return uint32_t(std::clamp(phases, 1, 128)); // DLSS asks for 72 at Ultra Performance
}

// SR in place of the TAA resolve. At the render size it writes u2, which is copied to the history (u3), then the output pass rewrites u2
// from the history. While upscaling it writes the full resolution path's image, whose downscale goes to u2 and the history.
class SuperResolutionPass
{
public:
   SuperResolutionPass();

   // "full_res" upscales when the render size is below the output size (the game's Resolution Scale), else SR runs at the render size
   // "taa" is null if the TAA's constants couldn't be read this frame
   SRResult Draw(ID3D11DeviceContext* context, const DeviceData& device_data, const ResolveResources& resources, const TaaConstants* taa, RenderSize render_size, RenderSize output_size, FullResPath& full_res);

   // For the Info tab
   float GetPreExposure() const
   {
      return pre_exposure.Get();
   }

private:
   using DrawData = SR::SuperResolutionImpl::DrawData;

   static bool CanWriteOutput(const ResolveResources& resources, RenderSize render_size, bool upscales);
   static bool HasOutputShaders(const DeviceData& device_data, bool upscales);
   bool UpdateSettings(SR::SuperResolutionImpl& sr, SR::InstanceData* instance, ID3D11DeviceContext* context, RenderSize render_size, RenderSize sr_output_size);
   static DrawData MakeDrawData(const ResolveResources& resources, const TaaConstants& taa, RenderSize render_size, bool reset, float pre_exposure_value);
   static bool DrawPreservingState(SR::SuperResolutionImpl& sr, SR::InstanceData* instance, ID3D11DeviceContext* context, const DeviceData& device_data, const DrawData& draw_data, ID3D11Resource* history, FullResPath* full_res);
   static bool WriteOutput(ID3D11DeviceContext* context, const DeviceData& device_data, ID3D11UnorderedAccessView* output_view, ID3D11Resource* history, ID3D11Resource* sr_output, RenderSize size);
   static ComPtr<ID3D11ShaderResourceView> CreateHistoryView(ID3D11DeviceContext* context, ID3D11Resource* history, ID3D11UnorderedAccessView* output_view);

   SR::SettingsData settings;
   RenderSize last_size;        // SR's last draw size, a change resets its history
   RenderSize last_output_size; // Likewise
   PreExposure pre_exposure;
};

// FSR 3 compares the settings with memcmp, so the padding has to be zero
inline SuperResolutionPass::SuperResolutionPass()
{
   std::memset(&settings, 0, sizeof(settings));
}

// Only with the TAA's constants, fitting textures and the shaders that write the output, else the game's TAA runs
inline SRResult SuperResolutionPass::Draw(ID3D11DeviceContext* context, const DeviceData& device_data, const ResolveResources& resources, const TaaConstants* taa, RenderSize render_size, RenderSize output_size, FullResPath& full_res)
{
   if (!taa)
      return SRResult::NoConstants;
   const bool upscales = render_size.width < output_size.width && render_size.height < output_size.height;
   if (!CanWriteOutput(resources, render_size, upscales))
      return SRResult::Unfit;
   if (!HasOutputShaders(device_data, upscales))
      return SRResult::NoOutputShader;

   RenderSize sr_output_size = render_size;
   FullResPath* upscaling = nullptr;
   if (upscales)
   {
      sr_output_size = output_size;
      upscaling = &full_res;
   }
   SR::SuperResolutionImpl& sr = *sr_implementations[device_data.sr_type];
   SR::InstanceData* instance = device_data.GetSRInstanceData();
   if (!UpdateSettings(sr, instance, context, render_size, sr_output_size))
      return SRResult::Failed;

   const float exposure_ratio = taa->GetExposureRatio();
   const bool reset = device_data.force_reset_sr || render_size != last_size || sr_output_size != last_output_size || pre_exposure.Drifts(exposure_ratio);
   DrawData draw_data = MakeDrawData(resources, *taa, render_size, reset, pre_exposure.Update(exposure_ratio, reset));
   if (upscaling)
      draw_data.output_color = upscaling->GetSROutput(context, output_size);
   if (!draw_data.output_color || !DrawPreservingState(sr, instance, context, device_data, draw_data, resources.history.get(), upscaling))
      return SRResult::Failed;
   last_size = render_size;
   last_output_size = sr_output_size;
   return SRResult::Drawn;
}

// SR writes the output at the render size, the history is a copy of it, and the output can't be one of SR's inputs. While upscaling SR
// writes the mod's image, and only the output's first mip is written and copied: the game sometimes gives its TAA an output with 10 mips
// (seen in the log), which SR itself couldn't take.
inline bool SuperResolutionPass::CanWriteOutput(const ResolveResources& resources, RenderSize render_size, bool upscales)
{
   ID3D11Resource* output = resources.output.get();
   ID3D11Resource* history = resources.history.get();
   if (!output || !resources.depth || !resources.mvs || !resources.color || !history)
      return false;
   if (output == history || output == resources.color.get() || output == resources.depth.get() || output == resources.mvs.get())
      return false;
   if (GetTextureSize(output) != render_size)
      return false;
   if (!upscales)
      return AreResourcesEqual(output, history);
   return GetTextureSize(history) == render_size && GetTextureFormat(output) == GetTextureFormat(history);
}

// The shaders that write the resolve's output from SR's: the output pass at the render size, the full resolution path's while upscaling
inline bool SuperResolutionPass::HasOutputShaders(const DeviceData& device_data, bool upscales)
{
   if (upscales)
      return FullResPath::CanFinishSR(device_data);
   return FindComputeShader(device_data, kTaaOutputShader) != nullptr;
}

// False if SR couldn't take the settings (e.g. its context couldn't be created)
inline bool SuperResolutionPass::UpdateSettings(SR::SuperResolutionImpl& sr, SR::InstanceData* instance, ID3D11DeviceContext* context, RenderSize render_size, RenderSize sr_output_size)
{
   settings.output_width = sr_output_size.width;
   settings.output_height = sr_output_size.height;
   settings.render_width = render_size.width;
   settings.render_height = render_size.height;
   settings.dynamic_resolution = false;
   settings.hdr = true;            // Linear HDR scene color
   settings.inverted_depth = true; // Reverse-Z
   settings.mvs_jittered = false;
   // The motion vectors are the NDC offset from the previous position: SR wants it in pixels, y down
   settings.mvs_x_scale = -0.5f * float(render_size.width);
   settings.mvs_y_scale = 0.5f * float(render_size.height);
   settings.auto_exposure = true;
   settings.render_preset = dlss_render_preset; // Picked in Luma's menu
   return sr.UpdateSettings(instance, context, settings);
}

// The resolve's textures, the view's jitter, planes and FOV, the pre-exposure and the frame time
inline SuperResolutionPass::DrawData SuperResolutionPass::MakeDrawData(const ResolveResources& resources, const TaaConstants& taa, RenderSize render_size, bool reset, float pre_exposure_value)
{
   DrawData draw_data;
   draw_data.reset = reset;
   draw_data.source_color = resources.color.get();
   draw_data.output_color = resources.output.get();
   draw_data.motion_vectors = resources.mvs.get();
   draw_data.depth_buffer = resources.depth.get();
   draw_data.render_width = render_size.width;
   draw_data.render_height = render_size.height;

   // The game's own jitter (if its count wasn't found) starts on the pixel's edge, which float rounding can push just past 0.5, where
   // XeSS rejects the frame
   const Jitter jitter = taa.GetJitter(render_size);
   draw_data.jitter_x = std::clamp(jitter.x, -0.5f, 0.5f);
   draw_data.jitter_y = std::clamp(jitter.y, -0.5f, 0.5f);
   // Each camera view has its own planes, and the FOV widens with speed
   draw_data.near_plane = taa.GetNearPlane();
   draw_data.far_plane = taa.GetFarPlane();
   draw_data.vert_fov = taa.GetVerticalFov();
   draw_data.pre_exposure = pre_exposure_value;
   draw_data.time_delta = taa.GetFrameTime();
   draw_data.frame_index = cb_luma_global_settings.FrameIndex;
   return draw_data;
}

// SR doesn't restore the pipeline state (FSR 4 and XeSS unbind the render targets), and the resolve's UAVs are unbound while it draws.
// Then the resolve's output (u2) and the history are written from SR's: while upscaling ("full_res") by the full resolution path, else by
// the output pass.
inline bool SuperResolutionPass::DrawPreservingState(SR::SuperResolutionImpl& sr, SR::InstanceData* instance, ID3D11DeviceContext* context, const DeviceData& device_data, const DrawData& draw_data, ID3D11Resource* history, FullResPath* full_res)
{
   // The game's own view of the output (u2), which its resolve writes through
   ComPtr<ID3D11UnorderedAccessView> output_view;
   context->CSGetUnorderedAccessViews(2, 1, output_view.put());
   if (!output_view)
      return false;

   DrawStateStack<DrawStateStackType::SimpleGraphics> graphics_state;
   graphics_state.Cache(context, device_data.uav_max_count);
   DrawStateStack<DrawStateStackType::Compute> compute_state;
   compute_state.Cache(context, device_data.uav_max_count);

   ID3D11UnorderedAccessView* const null_uavs[D3D11_1_UAV_SLOT_COUNT] = {};
   context->CSSetUnorderedAccessViews(0, device_data.uav_max_count, null_uavs, nullptr);
   const RenderSize render_size = {draw_data.render_width, draw_data.render_height};
   bool drawn = sr.Draw(instance, context, draw_data);
   if (drawn && full_res)
      full_res->FinishSR(context, device_data, output_view.get(), history, render_size);
   else if (drawn)
      drawn = WriteOutput(context, device_data, output_view.get(), history, draw_data.output_color, render_size);

   compute_state.Restore(context);
   graphics_state.Restore(context);
   return drawn;
}

// At the render size: the history is a copy of SR's output, and the output pass rewrites u2 from it, clamped to the TAA's range
inline bool SuperResolutionPass::WriteOutput(ID3D11DeviceContext* context, const DeviceData& device_data, ID3D11UnorderedAccessView* output_view, ID3D11Resource* history, ID3D11Resource* sr_output, RenderSize size)
{
   const ComPtr<ID3D11ShaderResourceView> history_view = CreateHistoryView(context, history, output_view);
   if (!history_view)
      return false;
   context->CopyResource(history, sr_output);
   ID3D11ShaderResourceView* const input = history_view.get();
   context->CSSetShader(FindComputeShader(device_data, kTaaOutputShader).get(), nullptr, 0);
   context->CSSetShaderResources(0, 1, &input);
   context->CSSetUnorderedAccessViews(0, 1, &output_view, nullptr);
   DispatchPixels(context, size);
   return true;
}

// The history in the output view's format (both are the same texture format), null if it can't be made
inline ComPtr<ID3D11ShaderResourceView> SuperResolutionPass::CreateHistoryView(ID3D11DeviceContext* context, ID3D11Resource* history, ID3D11UnorderedAccessView* output_view)
{
   ComPtr<ID3D11ShaderResourceView> view;
   D3D11_UNORDERED_ACCESS_VIEW_DESC output_desc = {};
   output_view->GetDesc(&output_desc);
   D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
   desc.Format = output_desc.Format;
   desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
   desc.Texture2D.MipLevels = 1;
   ComPtr<ID3D11Device> device;
   context->GetDevice(device.put());
   device->CreateShaderResourceView(history, &desc, view.put());
   return view;
}
