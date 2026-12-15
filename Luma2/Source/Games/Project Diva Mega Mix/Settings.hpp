#pragma once
#include "Luma.hpp"

namespace Diva {
using namespace Luma;
using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Sources::Binding;
constexpr std::string_view AA[] = {"Game MLAA", "Off", "DLAA", "SMAA"};
constexpr std::string_view QUALITY[] = {"Low", "Medium", "High", "Very high", "Ultra"};
const Settings::Setting SETTINGS[] = {
   {.key = "ProgressBlue", .label = "Progress Bar Blue", .category = "HUD", .game_table = "HUD", .default_value = 255, .range = Range{0, 255}, .live = true},
   {.key = "ProgressGreen", .label = "Progress Bar Green", .category = "HUD", .game_table = "HUD", .default_value = 255, .range = Range{0, 255}, .live = true},
   {.key = "ProgressRed", .label = "Progress Bar Red", .category = "HUD", .game_table = "HUD", .default_value = 255, .range = Range{0, 255}, .live = true},
   {.key = "SeparateUI", .label = "Separate Menu and Gameplay Brightness", .category = "HUD", .game_table = "HUD", .default_value = true, .live = true},
   {.key = "MenuWhite", .label = "Menu Paper White (nits)", .category = "HUD", .game_table = "HUD", .default_value = 203.f, .range = Range{40.f, 1000.f}, .live = true},
   {.key = "GameplayWhite", .label = "Gameplay Paper White (nits)", .category = "HUD", .game_table = "HUD", .default_value = 300.f, .range = Range{40.f, 1000.f}, .live = true},
   {.key = "UIFadeUp", .label = "Brighten Time (ms)", .category = "HUD", .game_table = "HUD", .default_value = 500.f, .range = Range{0.f, 2000.f}, .live = true},
   {.key = "UIFadeDown", .label = "Dim Time (ms)", .category = "HUD", .game_table = "HUD", .default_value = 100.f, .range = Range{0.f, 2000.f}, .live = true},
   {.key = "ShadowFilter", .label = "Gaussian Shadow Filter", .category = "Rendering", .game_table = "Rendering", .default_value = false, .live = true},
   {.key = "ReflectionFilter", .label = "Gaussian Reflection Filter", .category = "Rendering", .game_table = "Rendering", .default_value = false, .live = true},
   {.key = "GaussianBloom", .label = "Gaussian Bloom", .category = "Bloom", .game_table = "Bloom", .default_value = false, .live = true},
   {.key = "BloomSigma", .label = "Bloom Sigma", .category = "Bloom", .game_table = "Bloom", .default_value = 0.5f, .range = Range{0.1f, 2.f}, .live = true},
   {.key = "AntiAliasing", .label = "Anti-Aliasing", .category = "Rendering", .game_table = "Rendering", .default_value = Settings::EnumIndex{0}, .enum_labels = AA, .live = true},
   {.key = "XeGTAOEnable", .label = "Enable XeGTAO", .category = "Rendering", .game_table = "Rendering", .default_value = false, .live = true},
   {.key = "XeGTAOQuality", .label = "XeGTAO Quality", .category = "Rendering", .game_table = "Rendering", .default_value = Settings::EnumIndex{2}, .enum_labels = QUALITY, .live = true},
   {.key = "AutoExposureRate", .label = "Auto Exposure Rate", .category = "Rendering", .game_table = "Rendering", .default_value = 60, .range = Range{0, 240}, .live = true},
   {.key = "FrameLimitOverride", .label = "Frame Limit Override", .category = "Rendering", .game_table = "Rendering", .default_value = false, .live = true},
   {.key = "FrameLimit", .label = "Frame Limit", .category = "Rendering", .game_table = "Rendering", .default_value = 0, .range = Range{0, 500}, .live = true},
   {.key = "LimitMenus", .label = "Limit Menus", .category = "Rendering", .game_table = "Rendering", .default_value = true, .live = true},
   {.key = "SongHighlights", .label = "Song Highlights", .category = "Rendering", .game_table = "Rendering", .default_value = true, .live = true},
   {.key = "HideHUD", .label = "Hide HUD", .category = "Rendering", .game_table = "Rendering", .default_value = false, .live = true},
   {.key = "HideText", .label = "Hide Text", .category = "Rendering", .game_table = "Rendering", .default_value = false, .live = true},
   {.key = "DisableDepthOfField", .label = "Disable Depth Of Field", .category = "Rendering", .game_table = "Rendering", .default_value = false, .live = true},
   {.key = "WhiteClip", .label = "White Clip", .category = "Picture", .game_table = "Picture", .default_value = 0.135f, .range = Range{0.01f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.WhiteClip}, .live = true},
   {.key = "BloomStrength0", .label = "Bloom Strength 0", .category = "Bloom", .game_table = "Bloom", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.BloomStrength0}, .live = true},
   {.key = "BloomStrength1", .label = "Bloom Strength 1", .category = "Bloom", .game_table = "Bloom", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.BloomStrength1}, .live = true},
   {.key = "BloomStrength2", .label = "Bloom Strength 2", .category = "Bloom", .game_table = "Bloom", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.BloomStrength2}, .live = true},
   {.key = "BloomStrength3", .label = "Bloom Strength 3", .category = "Bloom", .game_table = "Bloom", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.BloomStrength3}, .live = true},
   {.key = "BloomStrength", .label = "Bloom Strength", .category = "Bloom", .game_table = "Bloom", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.BloomStrength}, .live = true},
   {.key = "PerChannelLuminanceReductionEmulateStrength", .label = "Per-Channel Luminance Loss", .category = "Picture", .game_table = "Picture", .default_value = 0.25f, .range = Range{0.f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.PerChannelLuminanceReductionEmulateStrength}, .live = true},
   {.key = "GammaCorrection22PaperWhite", .label = "Gamma 2.2 Paper White", .category = "Picture", .game_table = "Picture", .default_value = 203.f, .range = Range{0.01f, 1000.f}, .source = Binding{&cb_luma_global_settings.GameSettings.GammaCorrection22PaperWhite}, .live = true},
   {.key = "GammaPerceptualChrominanceCorrect", .label = "Gamma Chroma Correction", .category = "Picture", .game_table = "Picture", .default_value = 0.25f, .range = Range{0.f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.GammaPerceptualChrominanceCorrect}, .live = true},
   {.key = "LUTGaussianBlurStep", .label = "LUT Gaussian Blur Step", .category = "Picture", .game_table = "Picture", .default_value = 40.f, .range = Range{0.01f, 200.f}, .source = Binding{&cb_luma_global_settings.GameSettings.LUTGaussianBlurStep}, .live = true},
   {.key = "LUTGaussianBlurBias", .label = "LUT Gaussian Blur Bias", .category = "Picture", .game_table = "Picture", .default_value = 3.1f, .range = Range{0.01f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.LUTGaussianBlurBias}, .live = true},
   {.key = "FakeBT2020Chroma", .label = "Fake BT.2020 Chroma", .category = "Picture", .game_table = "Picture", .default_value = 0.125f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.FakeBT2020Chroma}, .live = true},
   {.key = "FakeBT2020Luma", .label = "Fake BT.2020 Luma", .category = "Picture", .game_table = "Picture", .default_value = 0.125f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.FakeBT2020Luma}, .live = true},
   {.key = "UpscaleMovPumboPow", .label = "Video HDR Shoulder Power", .category = "Picture", .game_table = "Picture", .default_value = 3.6f, .range = Range{0.01f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.UpscaleMovPumboPow}, .live = true},
   {.key = "UpscaleBGSpritesMax", .label = "Upscale Background Sprites Max", .category = "Picture", .game_table = "Picture", .default_value = 4.4f, .range = Range{0.01f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.UpscaleBGSpritesMax}, .live = true},
   {.key = "UpscaleBGSpritesExp", .label = "Upscale Background Sprites Exp", .category = "Picture", .game_table = "Picture", .default_value = 0.30f, .range = Range{0.01f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.UpscaleBGSpritesExp}, .live = true},
   {.key = "UpscaleToonMax", .label = "Toon Auto HDR Max", .category = "Picture", .game_table = "Picture", .default_value = 1.400f, .range = Range{0.01f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.UpscaleToonMax}, .live = true},
   {.key = "UpscaleToonExp", .label = "Toon Auto HDR Exp", .category = "Picture", .game_table = "Picture", .default_value = 0.18f, .range = Range{0.01f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.UpscaleToonExp}, .live = true},
   {.key = "HUDBrightnessHealthBar", .label = "HUD Brightness Health Bar", .category = "HUD", .game_table = "HUD", .default_value = 0.65f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.HUDBrightnessHealthBar}, .live = true},
   {.key = "HUDBrightnessHealthBarDelta", .label = "HUD Brightness Health Bar Delta", .category = "HUD", .game_table = "HUD", .default_value = 0.5f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.HUDBrightnessHealthBarDelta}, .live = true},
   {.key = "HUDBrightnessProgressBar", .label = "HUD Brightness Progress Bar", .category = "HUD", .game_table = "HUD", .default_value = 0.8f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.HUDBrightnessProgressBar}, .live = true},
   {.key = "HUDBrightnessCommonIcons", .label = "HUD Brightness Common Icons", .category = "HUD", .game_table = "HUD", .default_value = 0.5f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.HUDBrightnessCommonIcons}, .live = true},
   {.key = "HUDBrightnessNoteResponse", .label = "HUD Brightness Note Response", .category = "HUD", .game_table = "HUD", .default_value = 0.75f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.HUDBrightnessNoteResponse}, .live = true},
   {.key = "HUDBrightnessHoldComboBg", .label = "HUD Brightness Hold Combo Bg", .category = "HUD", .game_table = "HUD", .default_value = 0.5f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.HUDBrightnessHoldComboBg}, .live = true},
   {.key = "HUDBrightnessPJDLogo", .label = "HUD Brightness Game Logo", .category = "HUD", .game_table = "HUD", .default_value = 1.0f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.HUDBrightnessPJDLogo}, .live = true},
   {.key = "CGContrast", .label = "Contrast", .category = "Color grading", .game_table = "Colorgrading", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.CGContrast}, .live = true},
   {.key = "CGContrastMidGray", .label = "Contrast Mid Gray", .category = "Color grading", .game_table = "Colorgrading", .default_value = 36.f, .range = Range{0.01f, 200.f}, .source = Binding{&cb_luma_global_settings.GameSettings.CGContrastMidGray}, .live = true},
   {.key = "CGSaturation", .label = "Saturation", .category = "Color grading", .game_table = "Colorgrading", .default_value = 1.0275f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.CGSaturation}, .live = true},
   {.key = "CGHighlightsStrength", .label = "Highlights Strength", .category = "Color grading", .game_table = "Colorgrading", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.CGHighlightsStrength}, .live = true},
   {.key = "CGHighlightsMidGray", .label = "Highlights Mid Gray", .category = "Color grading", .game_table = "Colorgrading", .default_value = 36.f, .range = Range{0.01f, 200.f}, .source = Binding{&cb_luma_global_settings.GameSettings.CGHighlightsMidGray}, .live = true},
   {.key = "CGShadowsStrength", .label = "Shadows Strength", .category = "Color grading", .game_table = "Colorgrading", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.CGShadowsStrength}, .live = true},
   {.key = "CGShadowsMidGray", .label = "Shadows Mid Gray", .category = "Color grading", .game_table = "Colorgrading", .default_value = 36.f, .range = Range{0.01f, 200.f}, .source = Binding{&cb_luma_global_settings.GameSettings.CGShadowsMidGray}, .live = true},
   {.key = "XeGTAOFinalPower", .label = "XeGTAO Final Power", .category = "Picture", .game_table = "Picture", .default_value = 1.f, .range = Range{0.01f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.XeGTAOFinalPower}, .live = true},
   {.key = "SSSRadius", .label = "SSS Radius", .category = "Picture", .game_table = "Picture", .default_value = 1.f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.SSSRadius}, .live = true},
   {.key = "SSSEyeDodge", .label = "SSS Eye Dodge", .category = "Picture", .game_table = "Picture", .default_value = 0.f, .range = Range{0.f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.SSSEyeDodge}, .live = true},
   {.key = "FrameBlendRatio", .label = "Frame Blend Ratio", .category = "Picture", .game_table = "Picture", .default_value = 0.33f, .range = Range{0.f, 1.f}, .source = Binding{&cb_luma_global_settings.GameSettings.FrameBlendRatio}, .live = true},
   {.key = "NPRContourStrength", .label = "NPR Contour Strength", .category = "Picture", .game_table = "Picture", .default_value = 1.0f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.NPRContourStrength}, .live = true},
   {.key = "NPRContourRadius", .label = "NPR Contour Radius", .category = "Picture", .game_table = "Picture", .default_value = 1.0f, .range = Range{0.f, 10.f}, .source = Binding{&cb_luma_global_settings.GameSettings.NPRContourRadius}, .live = true},
};

inline void RegisterSettings()
{
   Settings::Register(SETTINGS);
   Shaders::Defines::Add({.name = "GAMMA_CORRECTION_RANGE_TYPE", .label = "Gamma Correction Range Type", .tooltip = "0 - Full range.\n1 - 0-1 only.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "SWAPCHAIN_CLAMP_COLORSPACE", .label = "Swapchain Clamp Colorspace", .tooltip = "Clamp colorspace against invalid colors.\n(Really only for OCD, as it should only be inconsequential black.)\n0 - Unclamped.\n1 - BT2020.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "SWAPCHAIN_TEST_USER_PEAK", .label = "Swapchain Test User Peak", .tooltip = "Show a simple white rectangle peak test.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_SDR_1", .label = "SDR Path", .tooltip = "SDR path.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_TONEMAP_SCALING", .label = "Tonemap Scaling", .tooltip = "HDR tonemap scaling.\n0 - Luminance (natural)\n1 - Max-Channel (saturation preserve)", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_TONEMAP_CLAMP", .label = "Tonemap Clamp", .tooltip = "(Only if CUSTOM_TONEMAP_SCALING is luminance scaled.)\nClamp overshoot from luma scaled HDR tonemap.\n0 - Unclamped (up to display).\n1 - Per channel clamp (blows out).\n2 - Scale down by max channel (sat preserving).", .default_value = 1, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_CLAMP_PEAK", .label = "Clamp Peak", .tooltip = "Clamp the absolute final color.\n0 - Unclamped (up to display).\n1 - Per channel clamp (blows out).\n2 - Scale down by max channel (sat preserving).\n3 - Per channel rolloff slightly above peak (blows out).", .default_value = 1, .range = Range{0, 3}});
   Shaders::Defines::Add({.name = "CUSTOM_GAMMA_CORRECTION_MODE", .label = "Gamma Correction Mode", .tooltip = "0 - Per-Channel.\n1 - Perceptual.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_FAKEBT2020", .label = "BT.2020 Expansion", .tooltip = "Encode BT2020 before gamma decode to push colors out to wcg.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_LUT_BLOWOUT_GAUSSIAN", .label = "LUT Blowout Gaussian", .tooltip = "Enable YCbCr LUT biased gaussian blur to stop steep chrominance drop offs in the curve.", .default_value = 1, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_LUT_BLOWOUT_GAUSSIAN_STOPS", .label = "LUT Blowout Gaussian Stops", .tooltip = "Enable YCbCr LUT biased gaussian blur responds to HDR stops.", .default_value = 1, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_PCC_QUALITY", .label = "Per-Channel Quality", .tooltip = "Quality of Per-CHannel Blowout blending.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_COLORGRADE", .label = "Color Grading", .tooltip = "Enable HDR luminance color grading.", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_COLORGRADE_SATORDER", .label = "Saturation Order", .tooltip = "Enable HDR global saturation slider.\n0 - Off\n1 - BT709 Before UI\n2 - BT2020 After UI", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_HUDBRIGHTNESS", .label = "HUD Brightness", .tooltip = "Sample shader texture resources to detect specific UI to change their brightness.\nElse, they are too bright.", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_HDTVREC709_1", .label = "Rec. 709 Output", .tooltip = "Decode color and swapchain to HDTV rec.709, like PS4's display output.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_GAMMACORRECT22", .label = "Gamma 2.2 Correction", .tooltip = "Enable Gamma Correction 2.2 for OS and displays missing it.", .default_value = 1, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_PROGRESSBAR", .label = "Song Progress Bar", .tooltip = "Play head progress bar.", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_PS4BLUR_1", .label = "PS4 Frame Blending", .tooltip = "PS4 frame blur / ghosting.", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_BLOOM_THRESHOLD_1", .label = "Bloom Threshold", .tooltip = "Bloom threshold mode.", .default_value = 0, .range = Range{0, 4}});
   Shaders::Defines::Add({.name = "CUSTOM_SSAA_FILTER", .label = "SSAA Filter", .tooltip = "SSAA downsample filter", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_HDRTONEMAPONSDR", .label = "HDR Tonemapping in SDR", .tooltip = "Use new HDR tonemapping in SDR path.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_ESM_COLOR_SIGMA", .label = "Shadow Filter Sigma", .tooltip = "Reduce shadow map gaussian blur steps.", .default_value = 4, .range = Range{0, 9}});
   Shaders::Defines::Add({.name = "CUSTOM_DWR_SIGMA", .label = "Reflection Filter Sigma", .tooltip = "Duplicate World Reflections sigma.", .default_value = 4, .range = Range{0, 9}});
   Shaders::Defines::Add({.name = "CUSTOM_SSS_HQBLUR", .label = "High Quality SSS", .tooltip = "Increase SSS blur taps.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_SSS_EYEDODGE", .label = "Exclude Eyes from SSS", .tooltip = "Eyes won't use SSS resolve results.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_PERCHANNELLUMAEMULATE", .label = "Emulate Per-Channel Luminance Loss", .tooltip = "Emulate luminance loss from LDR per-channel tonemapping on single channel bright colors.", .default_value = 1, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_TESTBGSPRITES", .label = "Debug Background Sprites", .tooltip = "Test BG Sprites layering.", .default_value = 0, .range = Range{0, 2}});
   Shaders::Defines::Add({.name = "CUSTOM_TONEMAP_IDENTIFY", .label = "Tonemap Identify", .tooltip = "Draw binary representation of tonemap uber variant number.", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_UPSCALE_MOV", .label = "Video Auto HDR", .tooltip = "PumboAutoHDR for FMV.\n0 - Off\n1 - On", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_UPSCALE_BGSPRITES", .label = "Background Sprite Auto HDR", .tooltip = "Auto HDR (Inverse Tonemap) for background 2D sprites in complex \"Future Tone\" scenes (e.g. Torinoko City).", .default_value = 0, .range = Range{0, 1}});
   Shaders::Defines::Add({.name = "CUSTOM_UPSCALE_TOON", .label = "Toon Auto HDR", .tooltip = "Auto HDR for flat toon scenes (e.g. Catch the Wave, Deep Sea City Underground, etc.).\n0 - Forced SDR\n1 - Treat as Complex\n2 - On\n3 - On (Ignore Customization Menu)", .default_value = 0, .range = Range{0, 3}});
   Shaders::Defines::Add({.name = "CUSTOM_UPGRADE_DEBUG", .label = "Upgrade Debug", .tooltip = "Show inputs into UpgradeToneMap().", .default_value = 0, .range = Range{0, 5}});
}
} // namespace Diva
