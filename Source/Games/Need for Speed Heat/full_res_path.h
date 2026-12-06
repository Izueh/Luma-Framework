#pragma once

#include "camera_capture.h"
#include "compute_shaders.h"
#include "taa_resolve.h"
#include "tonemap_constants.h"

// Upscaling's full resolution image. SR writes the output size; the game's post chain keeps running at the render size on a downscaled
// copy (bloom, exposure and the rest need no more). At the output size, on SR's image: a port of the game's motion blur, the game's local
// exposure composite and tonemap drawn a second time, and what the game drew between them (particles, the wheel blur, the depth of field)
// composited as upscaled layers; then a port of the game's final pass shows it, in place of the game's rescale. Each step has to read
// what the last one left at the render size: any other chain (another scene's) leaves the game's own final pass, so its spatial upscale.
constexpr uint32_t kUpscaleClampShader = "Heat Upscale Clamp CS"_h;
constexpr uint32_t kUpscaleDownscaleShader = "Heat Upscale Downscale CS"_h;
constexpr uint32_t kUpscaleMotionBlurShader = "Heat Upscale Motion Blur CS"_h;
constexpr uint32_t kUpscaleMotionBlurFixedTilesShader = "Heat Upscale Motion Blur Fixed Tiles CS"_h; // 20 px tiles
constexpr uint32_t kUpscaleAddLayerShader = "Heat Upscale Add Layer CS"_h;
constexpr uint32_t kUpscaleFinalShader = "Heat Upscale Final CS"_h;

class FullResPath
{
public:
   // Whether the shaders "FinishSR" needs are compiled (each later step checks its own)
   static bool CanFinishSR(const DeviceData& device_data);
   // SR's output texture at the output size, (re)made when the size changes. Null if it couldn't be made.
   ID3D11Resource* GetSROutput(ID3D11DeviceContext* context, RenderSize output_size);
   // After SR drew: its output clamped to the TAA's range in place, and downscaled into the resolve's output (u2) for the game's chain and
   // the history (u3)
   void FinishSR(ID3D11DeviceContext* context, const DeviceData& device_data, ID3D11UnorderedAccessView* resolve_output, ID3D11Resource* history, RenderSize render_size);

   // After the game's motion blur ("0x55409C98", or "0xF2344562" with 20 px tiles): the mod's port of it ("shader_name") at the output
   // size, on SR's image, with the game's bindings
   void RedrawMotionBlur(ID3D11DeviceContext* context, const DeviceData& device_data, uint32_t shader_name);
   // At the depth of field composite ("0x49999546", in the garage and on the 3D loading screens), which draws the scene into a new render
   // size target: the next step reads that one
   void FollowDepthOfField(ID3D11DeviceContext* context);
   // After the game's local exposure composite ("0xB6B72D10"): the same draw at the output size, on the image so far
   void RedrawLocalExposure(ID3D11DeviceContext* context, const DeviceData& device_data, const std::function<void()>& draw);
   // After the game's tonemap ("0x2C028EF1"): the same draw at the output size, with its pixel sized constants rescaled
   void RedrawTonemap(ID3D11DeviceContext* context, const DeviceData& device_data, const std::function<void()>& draw, CameraCapture& capture, RenderSize render_size);
   // In place of the game's final pass ("0xB5BACFB3"), if every step ran this frame. False to let the game's run.
   bool DrawFinal(ID3D11DeviceContext* context, const DeviceData& device_data);

   // Whether SR upscaled this frame, and no step fell back yet
   bool IsActive() const
   {
      return step != Step::None;
   }
   // At present
   void EndFrame()
   {
      step = Step::None;
      scene_target = nullptr;
   }

private:
   // How far this frame's full resolution image got
   enum class Step : uint8_t
   {
      None,
      Upscaled,
      MotionBlur,
      LocalExposure,
      Tonemap,
   };

   // A texture and its views
   struct Image
   {
      ComPtr<ID3D11Texture2D> texture;
      ComPtr<ID3D11ShaderResourceView> srv;
      ComPtr<ID3D11UnorderedAccessView> uav;
      ComPtr<ID3D11RenderTargetView> rtv;
   };

   static bool CreateImage(ID3D11Device* device, RenderSize size, DXGI_FORMAT format, UINT bind_flags, Image& image);
   bool CreateImages(ID3D11Device* device, RenderSize size);
   const Image& GetScene() const;
   bool ContinuesScene(ID3D11ShaderResourceView* input, const char* pass);
   void KeepScene(ID3D11DeviceContext* context, ID3D11View* view, UINT mip, DXGI_FORMAT format);
   void KeepSceneFromTarget(ID3D11DeviceContext* context);
   void KeepSceneFromOutput(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* output);
   static void CopyToHistory(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* output_view, ID3D11Resource* history);
   void AddLayer(ID3D11DeviceContext* context, const DeviceData& device_data, ID3D11ShaderResourceView* after);
   static ComPtr<ID3D11ShaderResourceView> GetPixelInput(ID3D11DeviceContext* context, UINT slot);
   bool UploadTonemapConstants(ID3D11DeviceContext* context, const float rows[16][4]);
   void SetOutputTarget(ID3D11DeviceContext* context, ID3D11RenderTargetView* target) const;

   Step step = Step::None;
   RenderSize size;      // The images' (the output size)
   Image sr_output;      // RGBA16F, SR's
   Image motion_blurred; // RGBA16F
   Image local_exposure; // RGBA16F
   Image tonemapped;     // R10G10B10A2, as the game's tonemap target
   // The game's render size image the last step left (the resolve's output, the redrawn pass's render target), which the next step has to
   // read, and its copy from then, before the game draws more on it
   ComPtr<ID3D11Resource> scene_target;
   Image scene_before;
   ComPtr<ID3D11SamplerState> linear_clamp;
   TonemapConstants tonemap_constants;  // The game's, read and rescaled
   ComPtr<ID3D11Buffer> tonemap_buffer; // Ours, for the second draw
   bool logged_images = false;
   bool logged_chain = false;
};

// The clamp and the downscale
inline bool FullResPath::CanFinishSR(const DeviceData& device_data)
{
   return FindComputeShader(device_data, kUpscaleClampShader) && FindComputeShader(device_data, kUpscaleDownscaleShader);
}

inline ID3D11Resource* FullResPath::GetSROutput(ID3D11DeviceContext* context, RenderSize output_size)
{
   if (size != output_size || !sr_output.texture)
   {
      ComPtr<ID3D11Device> device;
      context->GetDevice(device.put());
      if (!CreateImages(device.get(), output_size))
         return nullptr;
   }
   return sr_output.texture.get();
}

// All four and the downscale's sampler, or none. The layers are added in place on whichever image the scene got to, so each before the
// tonemapped one takes writes.
inline bool FullResPath::CreateImages(ID3D11Device* device, RenderSize output_size)
{
   size = {};
   if (!linear_clamp)
   {
      D3D11_SAMPLER_DESC desc = {};
      desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.MaxLOD = D3D11_FLOAT32_MAX;
      device->CreateSamplerState(&desc, linear_clamp.put());
   }
   constexpr UINT kWritable = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
   const bool created = linear_clamp && CreateImage(device, output_size, DXGI_FORMAT_R16G16B16A16_FLOAT, kWritable, sr_output) &&
                        CreateImage(device, output_size, DXGI_FORMAT_R16G16B16A16_FLOAT, kWritable, motion_blurred) &&
                        CreateImage(device, output_size, DXGI_FORMAT_R16G16B16A16_FLOAT, kWritable | D3D11_BIND_RENDER_TARGET, local_exposure) &&
                        CreateImage(device, output_size, DXGI_FORMAT_R10G10B10A2_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, tonemapped);
   if (!created)
   {
      if (!logged_images)
         Luma::Utils::Log::Warning("Heat: the upscaling images ({} x {}) couldn't be made", output_size.width, output_size.height);
      logged_images = true;
      return false;
   }
   size = output_size;
   return true;
}

// One texture with the views its bind flags allow
inline bool FullResPath::CreateImage(ID3D11Device* device, RenderSize image_size, DXGI_FORMAT format, UINT bind_flags, Image& image)
{
   image = {};
   D3D11_TEXTURE2D_DESC desc = {};
   desc.Width = image_size.width;
   desc.Height = image_size.height;
   desc.MipLevels = 1;
   desc.ArraySize = 1;
   desc.Format = format;
   desc.SampleDesc.Count = 1;
   desc.BindFlags = bind_flags;
   if (FAILED(device->CreateTexture2D(&desc, nullptr, image.texture.put())) || FAILED(device->CreateShaderResourceView(image.texture.get(), nullptr, image.srv.put())))
      return false;
   if ((bind_flags & D3D11_BIND_UNORDERED_ACCESS) && FAILED(device->CreateUnorderedAccessView(image.texture.get(), nullptr, image.uav.put())))
      return false;
   if ((bind_flags & D3D11_BIND_RENDER_TARGET) && FAILED(device->CreateRenderTargetView(image.texture.get(), nullptr, image.rtv.put())))
      return false;
   return true;
}

// SR can write slightly negative or huge values, which the game's post chain turns into NaN (the DLSS flicker): its output is clamped
// before the downscale reads it. Its shaders were checked first ("CanFinishSR"). The caller restores the compute state.
inline void FullResPath::FinishSR(ID3D11DeviceContext* context, const DeviceData& device_data, ID3D11UnorderedAccessView* resolve_output, ID3D11Resource* history, RenderSize render_size)
{
   ID3D11UnorderedAccessView* const sr_view = sr_output.uav.get();
   context->CSSetShader(FindComputeShader(device_data, kUpscaleClampShader).get(), nullptr, 0);
   context->CSSetUnorderedAccessViews(2, 1, &sr_view, nullptr);
   DispatchPixels(context, size);
   ID3D11UnorderedAccessView* const no_view = nullptr;
   context->CSSetUnorderedAccessViews(2, 1, &no_view, nullptr);

   ID3D11ShaderResourceView* const sr_input = sr_output.srv.get();
   ID3D11SamplerState* const sampler = linear_clamp.get();
   context->CSSetShader(FindComputeShader(device_data, kUpscaleDownscaleShader).get(), nullptr, 0);
   context->CSSetShaderResources(3, 1, &sr_input);
   context->CSSetSamplers(0, 1, &sampler);
   context->CSSetUnorderedAccessViews(1, 1, &resolve_output, nullptr);
   DispatchPixels(context, render_size);
   context->CSSetUnorderedAccessViews(1, 1, &no_view, nullptr);
   CopyToHistory(context, resolve_output, history);
   KeepSceneFromOutput(context, resolve_output);
   step = Step::Upscaled;
}

// The history (u3, the next frame's TAA input) as the resolve's output (its first mip), so a frame where the game's TAA runs instead
// continues from this one
inline void FullResPath::CopyToHistory(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* output_view, ID3D11Resource* history)
{
   D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
   output_view->GetDesc(&desc);
   if (desc.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D || desc.Texture2D.MipSlice != 0)
      return;
   const ComPtr<ID3D11Resource> output = GetViewResource(output_view);
   context->CopySubresourceRegion(history, 0, 0, 0, 0, output.get(), 0, nullptr);
}

// The game's bindings stay (its constants and render size inputs, moved from its pixel shader to the port's compute shader): only the color
// input becomes SR's image. Without the port, the next step falls back.
inline void FullResPath::RedrawMotionBlur(ID3D11DeviceContext* context, const DeviceData& device_data, uint32_t shader_name)
{
   if (step != Step::Upscaled)
      return;
   ComPtr<ID3D11ShaderResourceView> game_inputs[5];
   context->PSGetShaderResources(0, 5, PutArray(game_inputs));
   if (!ContinuesScene(game_inputs[1].get(), "the motion blur"))
      return;
   const ComPtr<ID3D11ComputeShader> shader = FindComputeShader(device_data, shader_name);
   ComPtr<ID3D11DeviceContext1> context1;
   if (!shader || FAILED(context->QueryInterface(context1.put())))
      return;
   ComPtr<ID3D11Buffer> constants;
   UINT first_constant = 0;
   UINT constant_count = 0;
   context1->PSGetConstantBuffers1(0, 1, constants.put(), &first_constant, &constant_count);
   if (!constants)
      return;
   AddLayer(context, device_data, game_inputs[1].get());
   KeepSceneFromTarget(context);

   DrawStateStack<DrawStateStackType::Compute> state;
   state.Cache(context, device_data.uav_max_count);
   SetOnlyComputeOutput(context, device_data.uav_max_count, 0, motion_blurred.uav.get());
   ID3D11ShaderResourceView* const inputs[5] = {game_inputs[0].get(), sr_output.srv.get(), game_inputs[2].get(), game_inputs[3].get(), game_inputs[4].get()};
   ID3D11Buffer* const constant_buffer = constants.get();
   context->CSSetShader(shader.get(), nullptr, 0);
   context->CSSetShaderResources(0, 5, inputs);
   context1->CSSetConstantBuffers1(0, 1, &constant_buffer, &first_constant, &constant_count);
   DispatchPixels(context, size);
   state.Restore(context);
   step = Step::MotionBlur;
}

// The scene moves on to the composite's target, with no copy: the next step's layer is against the last step's copy, so it holds the
// blur and what the game drew before it (the wheel blur). Pixels it leaves as they were add nothing.
inline void FullResPath::FollowDepthOfField(ID3D11DeviceContext* context)
{
   if (step != Step::Upscaled && step != Step::MotionBlur)
      return;
   const ComPtr<ID3D11ShaderResourceView> game_input = GetPixelInput(context, 0);
   if (!ContinuesScene(game_input.get(), "the depth of field"))
      return;
   ComPtr<ID3D11RenderTargetView> target;
   context->OMGetRenderTargets(1, target.put(), nullptr);
   scene_target = GetViewResource(target.get());
}

// Drawn on the image the scene got to (SR's, or the motion blurred one)
inline void FullResPath::RedrawLocalExposure(ID3D11DeviceContext* context, const DeviceData& device_data, const std::function<void()>& draw)
{
   if (step != Step::Upscaled && step != Step::MotionBlur)
      return;
   const ComPtr<ID3D11ShaderResourceView> game_input = GetPixelInput(context, 0);
   if (!ContinuesScene(game_input.get(), "the local exposure"))
      return;
   AddLayer(context, device_data, game_input.get());
   KeepSceneFromTarget(context);
   DrawStateStack<DrawStateStackType::SimpleGraphics> state;
   state.Cache(context, device_data.uav_max_count);
   SetOutputTarget(context, local_exposure.rtv.get());
   ID3D11ShaderResourceView* const source = GetScene().srv.get();
   context->PSSetShaderResources(0, 1, &source);
   draw();
   state.Restore(context);
   step = Step::LocalExposure;
}

// The full resolution image so far, before the tonemap
inline const FullResPath::Image& FullResPath::GetScene() const
{
   if (step == Step::LocalExposure)
      return local_exposure;
   if (step == Step::MotionBlur)
      return motion_blurred;
   return sr_output;
}

// Whether a redrawn pass reads what the last step left at the render size (as seen in game and in the garage: each pass reads the last
// one's target). Anything else is a chain the path doesn't know, so this frame stops here and gets the game's own upscale.
inline bool FullResPath::ContinuesScene(ID3D11ShaderResourceView* input, const char* pass)
{
   const ComPtr<ID3D11Resource> resource = GetViewResource(input);
   if (scene_target && resource.get() == scene_target.get())
      return true;
   if (!logged_chain)
      Luma::Utils::Log::Warning("Heat: {} doesn't read what the full resolution path's last step left, so this scene gets the game's own upscale", pass);
   logged_chain = true;
   step = Step::None;
   scene_target = nullptr;
   return false;
}

// The game's render size image as a step left it, and a copy, for what the game draws on it before the next step reads it. The local
// exposure's target is typeless with 10 mips (the bloom writes the others), so the copy is of the view's mip, in the view's
// format. Without a copy there's no next step.
inline void FullResPath::KeepScene(ID3D11DeviceContext* context, ID3D11View* view, UINT mip, DXGI_FORMAT format)
{
   scene_target = nullptr;
   const ComPtr<ID3D11Resource> target = GetViewResource(view);
   ComPtr<ID3D11Texture2D> texture;
   if (!target || FAILED(target->QueryInterface(texture.put())))
      return;
   D3D11_TEXTURE2D_DESC desc = {};
   texture->GetDesc(&desc);
   const RenderSize mip_size = {(std::max)(desc.Width >> mip, 1u), (std::max)(desc.Height >> mip, 1u)};
   D3D11_TEXTURE2D_DESC copy_desc = {};
   if (scene_before.texture)
      scene_before.texture->GetDesc(&copy_desc);
   if (copy_desc.Width != mip_size.width || copy_desc.Height != mip_size.height || copy_desc.Format != format)
   {
      ComPtr<ID3D11Device> device;
      context->GetDevice(device.put());
      if (!CreateImage(device.get(), mip_size, format, D3D11_BIND_SHADER_RESOURCE, scene_before))
         return;
   }
   context->CopySubresourceRegion(scene_before.texture.get(), 0, 0, 0, 0, texture.get(), D3D11CalcSubresource(mip, 0, desc.MipLevels), nullptr);
   scene_target = target;
}

// A redrawn pass's: its render target
inline void FullResPath::KeepSceneFromTarget(ID3D11DeviceContext* context)
{
   scene_target = nullptr;
   ComPtr<ID3D11RenderTargetView> target;
   context->OMGetRenderTargets(1, target.put(), nullptr);
   if (!target)
      return;
   D3D11_RENDER_TARGET_VIEW_DESC desc = {};
   target->GetDesc(&desc);
   if (desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D)
      KeepScene(context, target.get(), desc.Texture2D.MipSlice, desc.Format);
}

// SR's: the resolve's output (u2)
inline void FullResPath::KeepSceneFromOutput(ID3D11DeviceContext* context, ID3D11UnorderedAccessView* output)
{
   scene_target = nullptr;
   D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
   output->GetDesc(&desc);
   if (desc.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D)
      KeepScene(context, output, desc.Texture2D.MipSlice, desc.Format);
}

// What the game drew on its render size image since the last step ("after" against the copy), as an upscaled layer over the full
// resolution image, in place. Untouched pixels add nothing.
inline void FullResPath::AddLayer(ID3D11DeviceContext* context, const DeviceData& device_data, ID3D11ShaderResourceView* after)
{
   const ComPtr<ID3D11ComputeShader> shader = FindComputeShader(device_data, kUpscaleAddLayerShader);
   if (!shader)
      return;
   DrawStateStack<DrawStateStackType::Compute> state;
   state.Cache(context, device_data.uav_max_count);
   // The resolve's output may still be bound as a compute output
   SetOnlyComputeOutput(context, device_data.uav_max_count, 3, GetScene().uav.get());
   ID3D11ShaderResourceView* const inputs[2] = {after, scene_before.srv.get()};
   context->CSSetShader(shader.get(), nullptr, 0);
   context->CSSetShaderResources(4, 2, inputs);
   DispatchPixels(context, size);
   state.Restore(context);
}

// The game's pixel shader input at a slot, null if none
inline ComPtr<ID3D11ShaderResourceView> FullResPath::GetPixelInput(ID3D11DeviceContext* context, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   context->PSGetShaderResources(slot, 1, view.put());
   return view;
}

// Its constants are the game's for this frame, rescaled ("TonemapConstants"), bound from our own buffer for the second draw
inline void FullResPath::RedrawTonemap(ID3D11DeviceContext* context, const DeviceData& device_data, const std::function<void()>& draw, CameraCapture& capture, RenderSize render_size)
{
   if (step != Step::Upscaled && step != Step::MotionBlur && step != Step::LocalExposure)
      return;
   float rows[16][4] = {};
   if (!tonemap_constants.Read(context, capture, render_size, size, rows))
      return;
   const ComPtr<ID3D11ShaderResourceView> game_input = GetPixelInput(context, 0);
   if (!ContinuesScene(game_input.get(), "the tonemap") || !UploadTonemapConstants(context, rows))
      return;
   AddLayer(context, device_data, game_input.get());
   // The final pass has to read the game's tonemapped image; no copy, nothing is layered after the tonemap
   ComPtr<ID3D11RenderTargetView> game_target;
   context->OMGetRenderTargets(1, game_target.put(), nullptr);

   ID3D11ShaderResourceView* const source = GetScene().srv.get();
   DrawStateStack<DrawStateStackType::SimpleGraphics> state;
   state.Cache(context, device_data.uav_max_count);
   SetOutputTarget(context, tonemapped.rtv.get());
   ID3D11Buffer* const constants = tonemap_buffer.get();
   context->PSSetShaderResources(0, 1, &source);
   context->PSSetConstantBuffers(0, 1, &constants);
   draw();
   state.Restore(context);
   scene_target = GetViewResource(game_target.get());
   step = Step::Tonemap;
}

// Into our buffer, made at the first upload. False if it can't be made or written.
inline bool FullResPath::UploadTonemapConstants(ID3D11DeviceContext* context, const float rows[16][4])
{
   if (!tonemap_buffer)
   {
      ComPtr<ID3D11Device> device;
      context->GetDevice(device.put());
      const D3D11_BUFFER_DESC desc = {16 * 4 * sizeof(float), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
      if (FAILED(device->CreateBuffer(&desc, nullptr, tonemap_buffer.put())))
         return false;
   }
   D3D11_MAPPED_SUBRESOURCE mapped = {};
   if (FAILED(context->Map(tonemap_buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return false;
   std::memcpy(mapped.pData, rows, 16 * 4 * sizeof(float));
   context->Unmap(tonemap_buffer.get(), 0);
   return true;
}

// The full resolution target, covering it whole
inline void FullResPath::SetOutputTarget(ID3D11DeviceContext* context, ID3D11RenderTargetView* target) const
{
   context->OMSetRenderTargets(1, &target, nullptr);
   const D3D11_VIEWPORT viewport = {0.f, 0.f, float(size.width), float(size.height), 0.f, 1.f};
   context->RSSetViewports(1, &viewport);
}

// The game's bindings stay (its constants, the UI at t1, the lookup at t2 and s1, the back buffer at u0): only the shader and t0 change
inline bool FullResPath::DrawFinal(ID3D11DeviceContext* context, const DeviceData& device_data)
{
   if (step != Step::Tonemap)
      return false;
   ComPtr<ID3D11ShaderResourceView> game_input;
   context->CSGetShaderResources(0, 1, game_input.put());
   const ComPtr<ID3D11ComputeShader> shader = FindComputeShader(device_data, kUpscaleFinalShader);
   if (!ContinuesScene(game_input.get(), "the final pass") || !shader)
      return false;
   DrawStateStack<DrawStateStackType::Compute> state;
   state.Cache(context, device_data.uav_max_count);
   ID3D11ShaderResourceView* const source = tonemapped.srv.get();
   context->CSSetShader(shader.get(), nullptr, 0);
   context->CSSetShaderResources(0, 1, &source);
   DispatchPixels(context, size);
   state.Restore(context);
   return true;
}
