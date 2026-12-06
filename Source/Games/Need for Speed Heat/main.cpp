// Need for Speed Heat Luma mod (Frostbite, D3D11), based on the Need for Speed (2016) one, itself based on the Mass Effect Andromeda one.
// Replaces the game's TAA resolve with super resolution (DLSS, FSR 4, XeSS or FSR 3), with the engine's Halton (2, 3) jitter at SR's phase
// count and the game's pre-exposure, and sharpens textures (16x anisotropic filtering and the usual mip LOD bias). The game's Resolution
// Scale is a Luma setting: above 1 it supersamples, below 1 SR upscales at its own steps. Optionally raises the game's graphics past
// Ultra, through the engine's settings and the screen space reflections' constants.

#define GAME_NEED_FOR_SPEED_HEAT 1

// Frostbite input quirks (as in Mass Effect Andromeda and Need for Speed 2016): any message box breaks the game's input for good, and
// focus loss handling interferes too
#define DISABLE_AUTO_DEBUGGER 1
#define DISABLE_FOCUS_LOSS_SUPPRESSION 1
#define AVOID_INPUT_LOSS 1

#define GEOMETRY_SHADER_SUPPORT 0

#include "..\..\Core\core.hpp"

// The mod's headers build on core's types, so they come after it
#include "about.h"
#include "camera_capture.h"
#include "diagnostics.h"
#include "engine_jitter.h"
#include "engine_quality.h"
#include "full_res_path.h"
#include "render_scale.h"
#include "ssr_history.h"
#include "ssr_rays.h"
#include "super_resolution_pass.h"
#include "taa_resolve.h"
#include "upscaling_tiers.h"

static_assert(ENABLE_SR, "The mod replaces the TAA with super resolution: build it with the SR implementations on");

// What happened in the current frame
struct FrameState
{
   bool resolve_ran = false;
   SRResult sr_result = SRResult::Off;
   bool has_taa_constants = false;
   TaaConstants taa_constants = {}; // As SR got them

   // Null if they weren't read
   const TaaConstants* GetTaaConstants() const
   {
      if (!has_taa_constants)
         return nullptr;
      return &taa_constants;
   }
};

// The mod's state for a device, and its work at the TAA resolve and at present
struct NeedForSpeedHeatGameDeviceData final : public GameDeviceData
{
   DrawOrDispatchOverrideType ReplaceResolve(ID3D11DeviceContext* context, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& hashes, const std::function<void()>* draw);
   DrawOrDispatchOverrideType RedrawPostPass(ID3D11DeviceContext* context, const DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& hashes, const std::function<void()>* draw);
   DrawOrDispatchOverrideType DispatchReflections(ID3D11DeviceContext* context, const DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& hashes, int tier, const std::function<void()>* draw);
   void OnPresent(DeviceData& device_data);

   CameraCapture camera_capture;
   SuperResolutionPass super_resolution;
   FullResPath full_res;   // Upscaling's
   SsrRays ssr_rays;       // Reflection Quality's tiers
   SsrHistory ssr_history; // Reflection Quality's tiers
   Diagnostics diagnostics;
   FrameState frame;
   RenderSize render_size; // The resolve's color size

private:
   void UpdateRenderSize(const ResolveResources& resources);
   bool ReadTaaConstants(ID3D11DeviceContext* context, TaaConstants& constants);
   bool RunSuperResolution(ID3D11DeviceContext* context, DeviceData& device_data, const ResolveResources& resources);
   void UpdateTextureMipBias(DeviceData& device_data) const;
};

class NeedForSpeedHeat final : public Game
{
public:
   // Luma's global settings for the mod, at load
   static void SetLumaGlobals();

   void OnInit(bool async) override;
   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override;
   void OnDestroyDeviceData(DeviceData& device_data) override;
   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, ShaderStages stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override;
   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override;
   void LoadConfigs() override;
   void DrawImGuiSettings(DeviceData& device_data) override;

   // The camera capture's D3D11 hooks: overriding these makes core hook the calls. They run for every map, resource destruction and
   // vertex shader constant buffer binding of the game, so the cheap checks come first.
   void PostMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE& mapped) override;
   void OnResourceDestroyed(ID3D11Device* device, const ID3D11Resource* resource) override;
   bool PreVSSetConstantBuffers(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11Buffer** buffers, const UINT* first_constant, const UINT* num_constants) override;

#if DEVELOPMENT
   void DrawImGuiDevSettings(DeviceData& device_data) override;
#endif
#if DEVELOPMENT || TEST
   void PrintImGuiInfo(const DeviceData& device_data) override;
#endif
   // Luma's About tab
   void PrintImGuiAbout() override
   {
      DrawAbout();
   }

private:
   // The mod's state for a device whose data Luma created (it calls the game only for those)
   static NeedForSpeedHeatGameDeviceData& GetGameData(DeviceData& device_data)
   {
      return *static_cast<NeedForSpeedHeatGameDeviceData*>(device_data.game);
   }
   static const NeedForSpeedHeatGameDeviceData& GetGameData(const DeviceData& device_data)
   {
      return *static_cast<const NeedForSpeedHeatGameDeviceData*>(device_data.game);
   }
   // Null until Luma created the device's data: the hooks can run before
   static NeedForSpeedHeatGameDeviceData* FindGameData(const DeviceData* device_data)
   {
      if (!device_data || !device_data->game)
         return nullptr;
      return static_cast<NeedForSpeedHeatGameDeviceData*>(device_data->game);
   }
   static NeedForSpeedHeatGameDeviceData* FindGameData(const ID3D11DeviceContext* context)
   {
      const CommandListData* cmd_list_data = GetCommandListData(context);
      if (!cmd_list_data)
         return nullptr;
      return FindGameData(cmd_list_data->device_data);
   }
   // The game renders on the immediate context; deferred ones record command lists on its worker threads
   static bool IsImmediate(ID3D11DeviceContext* context)
   {
      return context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
   }

   void UpdateEngineSettings(const DeviceData& device_data, const NeedForSpeedHeatGameDeviceData& data);
   static SR::Type GetUpscaler(const DeviceData& device_data);

   // The engine's settings are process wide, like the game object
   bool engine_settings_searched = false;
   Frostbite::SettingsLookup settings_lookup;
   EngineJitter engine_jitter;
   EngineQuality engine_quality;
   RenderScale render_scale;
};

// SR (or the Development TAA bypass) in place of the resolve, else the game's runs. A resolve with other outputs runs first, then SR
// overwrites its color and history.
DrawOrDispatchOverrideType NeedForSpeedHeatGameDeviceData::ReplaceResolve(ID3D11DeviceContext* context, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& hashes, const std::function<void()>* draw)
{
   frame.resolve_ran = true;
   const ResolveResources resources = GetResolveResources(context);
   UpdateRenderSize(resources);

   const bool game_ran = draw && HasOtherTaaOutputs(hashes);
   if (game_ran)
      (*draw)();
   if (diagnostics.TryBypassTAA(context, resources))
      return DrawOrDispatchOverrideType::Replaced;
   if (IsSRSelected(device_data) && RunSuperResolution(context, device_data, resources))
      return DrawOrDispatchOverrideType::Replaced;
   if (game_ran)
      return DrawOrDispatchOverrideType::Replaced;
   return DrawOrDispatchOverrideType::None;
}

// End of frame: SR's history restarts after any frame it didn't draw
void NeedForSpeedHeatGameDeviceData::OnPresent(DeviceData& device_data)
{
   UpdateTextureMipBias(device_data);
   device_data.force_reset_sr = !device_data.has_drawn_sr;
   device_data.has_drawn_sr = false;
   device_data.has_drawn_main_post_processing = false;

   diagnostics.OnFrameEnd(frame.resolve_ran, frame.sr_result, frame.GetTaaConstants(), render_size);
   frame = {};
   camera_capture.EndFrame();
   full_res.EndFrame();
}

// The mod's port of the game's motion blur pass in these hashes, 0 if it isn't one
static uint32_t FindMotionBlurPort(const ShaderHashesList<OneShaderPerPipeline>& hashes)
{
   constexpr uint32_t kMotionBlurHash = 0x55409C98;
   constexpr uint32_t kMotionBlurFixedTilesHash = 0xF2344562; // With 20 px tiles (the garage, and in game at 50%)
   if (hashes.Contains(kMotionBlurHash, ShaderStages::Pixel))
      return kUpscaleMotionBlurShader;
   if (hashes.Contains(kMotionBlurFixedTilesHash, ShaderStages::Pixel))
      return kUpscaleMotionBlurFixedTilesShader;
   return 0;
}

// While SR upscaled this frame: the game's motion blur, local exposure composite and tonemap draw again at the output size (the motion
// blur as the mod's port), and the final pass is replaced. The game's own draws still run first, for the rest of its chain at the render
// size. The depth of field composite only moves the scene to its target.
DrawOrDispatchOverrideType NeedForSpeedHeatGameDeviceData::RedrawPostPass(ID3D11DeviceContext* context, const DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& hashes, const std::function<void()>* draw)
{
   constexpr uint32_t kDepthOfFieldHash = 0x49999546;
   constexpr uint32_t kLocalExposureHash = 0xB6B72D10;
   constexpr uint32_t kTonemapHash = 0x2C028EF1;
   constexpr uint32_t kFinalHash = 0xB5BACFB3;
   if (!full_res.IsActive() || !draw)
      return DrawOrDispatchOverrideType::None;
   if (hashes.Contains(kFinalHash, ShaderStages::Compute))
   {
      if (full_res.DrawFinal(context, device_data))
         return DrawOrDispatchOverrideType::Replaced;
      return DrawOrDispatchOverrideType::None;
   }
   if (const uint32_t motion_blur_port = FindMotionBlurPort(hashes))
   {
      (*draw)();
      full_res.RedrawMotionBlur(context, device_data, motion_blur_port);
      return DrawOrDispatchOverrideType::Replaced;
   }
   if (hashes.Contains(kDepthOfFieldHash, ShaderStages::Pixel))
   {
      full_res.FollowDepthOfField(context);
      return DrawOrDispatchOverrideType::None;
   }
   if (hashes.Contains(kLocalExposureHash, ShaderStages::Pixel))
   {
      (*draw)();
      full_res.RedrawLocalExposure(context, device_data, *draw);
      return DrawOrDispatchOverrideType::Replaced;
   }
   if (hashes.Contains(kTonemapHash, ShaderStages::Pixel))
   {
      (*draw)();
      full_res.RedrawTonemap(context, device_data, *draw, camera_capture, render_size);
      return DrawOrDispatchOverrideType::Replaced;
   }
   return DrawOrDispatchOverrideType::None;
}

// Reflection Quality's tiers past Ultra: the screen space reflections' rays, then their temporal filter (ours)
DrawOrDispatchOverrideType NeedForSpeedHeatGameDeviceData::DispatchReflections(ID3D11DeviceContext* context, const DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& hashes, int tier, const std::function<void()>* draw)
{
   if (!draw)
      return DrawOrDispatchOverrideType::None;
   const DrawOrDispatchOverrideType rays = ssr_rays.OnDispatch(context, camera_capture, hashes, tier, *draw);
   if (rays != DrawOrDispatchOverrideType::None)
      return rays;
   return ssr_history.OnDispatch(context, device_data, camera_capture, hashes, tier, *draw);
}

// The color input's size: the game's Resolution Scale times the screen's
void NeedForSpeedHeatGameDeviceData::UpdateRenderSize(const ResolveResources& resources)
{
   const RenderSize color_size = GetTextureSize(resources.color.get());
   if (color_size.width > 0)
      render_size = color_size;
}

// From where the game wrote the TAA's constants this frame: their first row has to hold this frame's size, and their rows the view. False
// if they can't be read.
bool NeedForSpeedHeatGameDeviceData::ReadTaaConstants(ID3D11DeviceContext* context, TaaConstants& constants)
{
   const CameraCapture::Binding binding = GetTaaConstantsBinding(context);
   if (!binding.buffer || !camera_capture.ReadMapped(binding, &constants, sizeof(constants)))
      return false;
   return constants.GetSize() == render_size && constants.HasView();
}

// SR in place of the resolve, with the jitter, planes and FOV the game gave its TAA. False if the game's resolve has to run instead.
bool NeedForSpeedHeatGameDeviceData::RunSuperResolution(ID3D11DeviceContext* context, DeviceData& device_data, const ResolveResources& resources)
{
   frame.has_taa_constants = ReadTaaConstants(context, frame.taa_constants);
   const TaaConstants* taa = frame.GetTaaConstants();
   const RenderSize output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
   frame.sr_result = super_resolution.Draw(context, device_data, resources, taa, render_size, output_size, full_res);
   diagnostics.OnSRResult(frame.sr_result, device_data.sr_type, taa, render_size, resources);
   if (frame.sr_result != SRResult::Drawn)
      return false;
   device_data.has_drawn_sr = true;
   device_data.has_drawn_main_post_processing = true;
   return true;
}

// SR's bias at native (-1 for DLSS and FSR, 0 for XeSS), -1 for the game's TAA, 0 without either; shifted by the resolution scale, never
// above 0 (as in Need for Speed 2016)
void NeedForSpeedHeatGameDeviceData::UpdateTextureMipBias(DeviceData& device_data) const
{
   if (!enable_samplers_upgrade || custom_texture_mip_lod_bias_offset)
      return;
   float bias = 0.f;
   if (frame.resolve_ran && render_size.height > 0)
   {
      const float height = float(render_size.height);
      float taa_bias = -1.f;
      if (frame.sr_result == SRResult::Drawn)
         taa_bias = SR::GetMipLODBias(device_data.sr_type, height, height);
      const float scale = height / (std::max)(device_data.output_resolution.y, 1.f);
      bias = (std::min)(taa_bias + std::log2(scale), 0.f);
   }

   // Core reads it under a shared lock from any thread, and only this thread writes it
   if (device_data.texture_mip_lod_bias_offset == bias)
      return;
   const std::unique_lock lock(s_mutex_samplers);
   device_data.texture_mip_lod_bias_offset = bias;
}

// Anti-aliasing, or upscaling below the output resolution, with sharper textures
void NeedForSpeedHeat::SetLumaGlobals()
{
   // SetGlobals() copies every string, so none can be null (the dll would fail to load)
   Globals::SetGlobals(PROJECT_NAME, "Need for Speed Heat Luma mod", "", 1);
   Globals::DEVELOPMENT_STATE = Globals::ModDevelopmentState::WorkInProgress;

   // No HDR or format upgrades, and no display composition pass (it darkens the game's SDR swapchain). The game's own HDR is untouched.
   swapchain_format_upgrade_type = TextureFormatUpgradesType::None;
   swapchain_upgrade_type = SwapchainUpgradeType::None;
   texture_format_upgrades_type = TextureFormatUpgradesType::None;
   force_disable_display_composition = true;

   // Exclusive fullscreen stays allowed, as in the game (preventing it also adds a waitable object to the swapchain)
   prevent_fullscreen_state = false;

   auto_dump = false;

   // 16x anisotropic filtering, plus an additive mip LOD bias (mode 4, set every frame at present)
   enable_samplers_upgrade = true;
   samplers_upgrade_mode = 4;
}

// Once, when Luma starts. No game shaders are replaced, so no Luma constant buffers are needed.
void NeedForSpeedHeat::OnInit(bool async)
{
   luma_settings_cbuffer_index = -1;
   luma_data_cbuffer_index = -1;
   luma_ui_cbuffer_index = -1;
   native_shaders_definitions.emplace(kTaaOutputShader, ShaderDefinition{"Luma_NFSHeat_TaaOutput", D3D11_SHVER_COMPUTE_SHADER});
   native_shaders_definitions.emplace(kUpscaleClampShader, ShaderDefinition{"Luma_NFSHeat_Upscale", D3D11_SHVER_COMPUTE_SHADER, nullptr, "Clamp"});
   native_shaders_definitions.emplace(kUpscaleDownscaleShader, ShaderDefinition{"Luma_NFSHeat_Upscale", D3D11_SHVER_COMPUTE_SHADER, nullptr, "Downscale"});
   native_shaders_definitions.emplace(kUpscaleMotionBlurShader, ShaderDefinition{"Luma_NFSHeat_MotionBlur", D3D11_SHVER_COMPUTE_SHADER});
   native_shaders_definitions.emplace(kUpscaleMotionBlurFixedTilesShader, ShaderDefinition{"Luma_NFSHeat_MotionBlur", D3D11_SHVER_COMPUTE_SHADER, nullptr, nullptr, {{"MOTION_BLUR_FIXED_TILE_SIZE", "20"}}});
   native_shaders_definitions.emplace(kUpscaleAddLayerShader, ShaderDefinition{"Luma_NFSHeat_Upscale", D3D11_SHVER_COMPUTE_SHADER, nullptr, "AddLayer"});
   native_shaders_definitions.emplace(kUpscaleFinalShader, ShaderDefinition{"Luma_NFSHeat_Upscale", D3D11_SHVER_COMPUTE_SHADER, nullptr, "Final"});
   native_shaders_definitions.emplace(kSsrFilterShader, ShaderDefinition{"Luma_NFSHeat_SsrFilter", D3D11_SHVER_COMPUTE_SHADER});
}

// The mod's state for the game's device
void NeedForSpeedHeat::OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data)
{
   device_data.game = new NeedForSpeedHeatGameDeviceData;
}

// GameDeviceData has no virtual destructor, so it's deleted as the mod's type
void NeedForSpeedHeat::OnDestroyDeviceData(DeviceData& device_data)
{
   delete static_cast<NeedForSpeedHeatGameDeviceData*>(device_data.game);
   device_data.game = nullptr;
}

// Every draw and dispatch of the game: the TAA resolve's are replaced, past Ultra the reflections' passes run with their tier's constants,
// and while upscaling a few post passes draw again
DrawOrDispatchOverrideType NeedForSpeedHeat::OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, ShaderStages stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func)
{
   if (!IsTaaResolve(original_shader_hashes))
   {
      if (!IsImmediate(native_device_context))
         return DrawOrDispatchOverrideType::None;
      NeedForSpeedHeatGameDeviceData& game_data = GetGameData(device_data);
      const DrawOrDispatchOverrideType reflections = game_data.DispatchReflections(native_device_context, device_data, original_shader_hashes, engine_quality.tiers[kReflectionQualityOption], original_draw_dispatch_func);
      if (reflections != DrawOrDispatchOverrideType::None)
         return reflections;
      return game_data.RedrawPostPass(native_device_context, device_data, original_shader_hashes, original_draw_dispatch_func);
   }
   // For the SR status icon in Luma's settings
   device_data.taa_detected = true;

   NeedForSpeedHeatGameDeviceData& data = GetGameData(device_data);
   // The game dispatches the resolve on the immediate context, where SR draws
   if (!IsImmediate(native_device_context))
   {
      data.diagnostics.OnDeferredResolve();
      return DrawOrDispatchOverrideType::None;
   }
   return data.ReplaceResolve(native_device_context, device_data, original_shader_hashes, original_draw_dispatch_func);
}

// The end of each frame. The engine's settings first: the device's frame end forgets this frame's camera, which their lookup waits for.
void NeedForSpeedHeat::OnPresent(ID3D11Device* native_device, DeviceData& device_data)
{
   NeedForSpeedHeatGameDeviceData& data = GetGameData(device_data);
   UpdateEngineSettings(device_data, data);
   data.OnPresent(device_data);
}

// The engine's jitter count, the quality options' settings and the Resolution Scale are looked up at the first frame in game (one with
// a camera), and set every frame
void NeedForSpeedHeat::UpdateEngineSettings(const DeviceData& device_data, const NeedForSpeedHeatGameDeviceData& data)
{
   if (!engine_settings_searched && data.camera_capture.GetCamera())
   {
      engine_settings_searched = true;
      settings_lookup.Find("WorldRender");
      engine_jitter.Find(settings_lookup);
      engine_quality.Find(settings_lookup);
      render_scale.Find(settings_lookup);
   }
   uint32_t sr_phases = 0;
   if (IsSRSelected(device_data))
      sr_phases = GetSRJitterPhases(device_data);
   engine_jitter.Apply(sr_phases);
   engine_quality.Apply();
   render_scale.Apply(GetUpscaler(device_data));
}

// The selected SR type, which upscales below a Resolution Scale of 1; none without SR
SR::Type NeedForSpeedHeat::GetUpscaler(const DeviceData& device_data)
{
   if (!IsSRSelected(device_data))
      return SR::Type::None;
   return device_data.sr_type;
}

// The Resolution Scale and the quality options' tiers from Luma.toml
void NeedForSpeedHeat::LoadConfigs()
{
   render_scale.LoadConfig();
   for (size_t option = 0; option < kQualityOptionCount; option++)
   {
      int tier = 0;
      Config::Get(NAME, kQualityOptions[option].config_key, tier);
      engine_quality.tiers[option] = std::clamp(tier, 0, kTierCount - 1);
   }
}

// Luma's settings tab: the Resolution Scale, then the quality options past the game's Ultra, named after the game's own
void NeedForSpeedHeat::DrawImGuiSettings(DeviceData& device_data)
{
   render_scale.DrawSetting(GetUpscaler(device_data));
   ImGui::SeparatorText("Beyond Ultra");
   ImGui::TextWrapped("For the game's graphics at Ultra. Higher tiers cost more GPU time.");
   for (size_t option = 0; option < kQualityOptionCount; option++)
   {
      const QualityOption& quality_option = kQualityOptions[option];
      int& tier = engine_quality.tiers[option];
      if (ImGui::SliderInt(quality_option.name, &tier, 0, kTierCount - 1, kTierNames[tier], ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput))
         Config::Set(NAME, quality_option.config_key, tier);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("%s", quality_option.tooltip);
   }
}

#if DEVELOPMENT
// Luma's dev settings, Development builds only
void NeedForSpeedHeat::DrawImGuiDevSettings(DeviceData& device_data)
{
   GetGameData(device_data).diagnostics.DrawDevSettings();
}
#endif

#if DEVELOPMENT || TEST
// Luma's Info tab, Development and Test builds
void NeedForSpeedHeat::PrintImGuiInfo(const DeviceData& device_data)
{
   const NeedForSpeedHeatGameDeviceData& data = GetGameData(device_data);
   data.diagnostics.DrawInfo(device_data.texture_mip_lod_bias_offset, data.super_resolution.GetPreExposure(), engine_jitter.Describe());
}
#endif

// Records the large dynamic constant buffers' CPU memory, where the camera and the TAA's constants are read. From any context: the game
// also uploads on its worker threads. Every write counts: the game suballocates with no overwrite maps and renames with discards.
void NeedForSpeedHeat::PostMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   const bool writes = type == D3D11_MAP_WRITE || type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE_NO_OVERWRITE;
   if (!writes || !mapped.pData)
      return;
   ID3D11Buffer* buffer = AsBuffer(resource);
   if (!buffer)
      return;
   D3D11_BUFFER_DESC desc = {};
   buffer->GetDesc(&desc);
   if (!CameraCapture::MayHoldCamera(desc))
      return;
   if (NeedForSpeedHeatGameDeviceData* game_data = FindGameData(context))
      game_data->camera_capture.OnBufferMapped(buffer, mapped.pData, desc.ByteWidth);
}

// So a destroyed buffer's reused address isn't taken for the old mapping
void NeedForSpeedHeat::OnResourceDestroyed(ID3D11Device* device, const ID3D11Resource* resource)
{
   if (NeedForSpeedHeatGameDeviceData* game_data = FindGameData(GetDeviceData(device)))
      game_data->camera_capture.OnBufferDestroyed(resource);
}

// The game binds the camera on the immediate context. The camera only marks the first frame in game, so this stops once the engine's
// settings are found (on the same thread, at present). Never skips the game's call.
bool NeedForSpeedHeat::PreVSSetConstantBuffers(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11Buffer** buffers, const UINT* first_constant, const UINT* num_constants)
{
   const CameraCapture::Binding binding = CameraCapture::FindBinding(start, count, buffers, first_constant);
   if (!binding.buffer || !IsImmediate(context) || engine_settings_searched)
      return false;
   if (NeedForSpeedHeatGameDeviceData* game_data = FindGameData(context))
      game_data->camera_capture.OnCameraBound(binding, game_data->render_size);
   return false;
}

// The globals and the game before core starts: "SetGame()" also installs the hooks the game's overrides need. Always TRUE: Luma is the
// game's dxgi.dll, so a failed load would stop the game.
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      NeedForSpeedHeat::SetLumaGlobals();
      SetGame<NeedForSpeedHeat>();
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);
   return TRUE;
}
