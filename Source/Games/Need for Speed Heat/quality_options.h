#pragma once

#include <array>
#include <span>

// Luma's quality options past the game's Ultra: each is named after the game's own graphics option and raises the engine settings
// that option controls. The engine's names, offsets and the game's preset values are from the settings dumps at each preset.
// The steps assume the game is at Ultra.

// How an engine settings field is stored
enum class FieldType : uint8_t
{
   Bool,
   Uint,
   Float,
};

// One engine settings field: where it is, every value the game's presets give it (anything else means it's not the field), and its
// value at each of Luma's tiers
struct EngineField
{
   const char* container;
   uint16_t offset;
   FieldType type;
   std::array<float, 4> game_values; // Low to Ultra, repeated where they're the same
   std::array<float, 3> tiers;       // Ultra+, Ultra++, Ultra+++
};

// A Luma option: the game's name for it, its key in Luma.toml, what it raises, and its fields
struct QualityOption
{
   const char* name;
   const char* config_key;
   const char* tooltip;
   std::span<const EngineField> fields;
};

constexpr const char* kTierNames[] = {"Game", "Ultra+", "Ultra++", "Ultra+++"};
constexpr int kTierCount = int(std::size(kTierNames));

// The planar reflections (car paint, and the floors inside a level's reflection volumes): their resolution (0.4 of the screen at every
// preset), the meshes' detail in them (the lowest level of detail at every preset), and the lights' shadows in them. Lakes and puddles
// are screen space reflections, which no engine setting raises past Ultra: their tiers patch the passes' constants ("SsrRays") and run
// our temporal filter ("SsrHistory").
constexpr EngineField kReflectionFields[] = {
   {"WorldRender", 0x3D4, FieldType::Float, {0.4f, 0.4f, 0.4f, 0.4f}, {0.6f, 0.8f, 1.f}},  // LocalPlanarReflectionViewScale
   {"WorldRender", 0x3FC, FieldType::Float, {0.1f, 0.1f, 0.1f, 0.1f}, {0.25f, 0.5f, 1.f}}, // LocalPlanarReflectionLodScale
   {"Mesh", 0x06B, FieldType::Bool, {1, 1, 1, 1}, {1, 0, 0}},                              // ForceLowestLodInPlanarReflectionsEnable
   {"WorldRender", 0x30C, FieldType::Uint, {128, 128, 128, 128}, {256, 256, 512}},         // ReflectionLocalLightShadowResolution
};

// Ambient occlusion's samples (the presets only pick the method and its resolution)
constexpr EngineField kAmbientOcclusionFields[] = {
   {"PostProcess", 0x0E0, FieldType::Uint, {2, 2, 2, 2}, {3, 4, 6}}, // AdvancedAOLocalSamples
   {"PostProcess", 0x230, FieldType::Uint, {2, 2, 2, 2}, {3, 4, 6}}, // AdvancedAODistantSamples
   {"PostProcess", 0x170, FieldType::Uint, {4, 4, 4, 4}, {6, 8, 8}}, // DynamicAOSampleDirCount
   {"PostProcess", 0x0C4, FieldType::Uint, {2, 2, 2, 2}, {3, 4, 4}}, // DynamicAOSampleStepCount
};

// The sun's shadow maps and how far meshes cast shadows. Not the distant shadow cache: its size doesn't change in game.
constexpr EngineField kShadowFields[] = {
   {"WorldRender", 0x094, FieldType::Uint, {768, 1024, 1296, 1600}, {2048, 3072, 4096}}, // ShadowmapResolution
   {"Mesh", 0x04C, FieldType::Float, {0.75f, 1.f, 1.25f, 1.5f}, {1.75f, 2.f, 2.5f}},     // ShadowDistanceScale
};

// Transparency, particles and distortion at full resolution instead of half
constexpr EngineField kEffectsFields[] = {
   {"WorldRender", 0x208, FieldType::Bool, {1, 1, 1, 1}, {0, 0, 0}},   // DistortionHalfResEnable
   {"WorldRender", 0x20D, FieldType::Bool, {1, 1, 1, 1}, {1, 0, 0}},   // HalfResEnable
   {"EmitterSystem", 0x0EE, FieldType::Bool, {1, 1, 1, 1}, {1, 0, 0}}, // QuadHalfResEnable
   {"WorldRender", 0x210, FieldType::Bool, {1, 1, 1, 1}, {1, 1, 0}},   // TransparencyShadowmapsHalfRes
};

// Depth of field at full resolution, and motion blur's samples (up to the shader's own sample cap)
constexpr EngineField kPostProcessFields[] = {
   {"PostProcess", 0x258, FieldType::Bool, {1, 1, 1, 1}, {1, 0, 0}},        // SpriteDofHalfResolutionEnable
   {"WorldRender", 0x174, FieldType::Uint, {10, 16, 20, 24}, {32, 40, 48}}, // MotionBlurMaxSampleCount
};

// Level of detail and the distant buildings' draw distance
constexpr EngineField kGeometryFields[] = {
   {"Mesh", 0x038, FieldType::Float, {0.75f, 1.f, 1.3f, 1.5f}, {2.f, 2.5f, 3.f}},          // GlobalLodScale
   {"Render", 0x038, FieldType::Float, {50.f, 70.f, 100.f, 150.f}, {200.f, 250.f, 300.f}}, // EdgeModelViewDistance
};

// The terrain's level of detail and its decals' draw distance
constexpr EngineField kTerrainFields[] = {
   {"VisualTerrain", 0x05C, FieldType::Float, {1.f, 1.1f, 1.1f, 1.1f}, {1.25f, 1.5f, 1.75f}}, // LodScale
   {"VisualTerrain", 0x0A8, FieldType::Float, {1.f, 1.2f, 1.7f, 2.f}, {2.5f, 3.f, 3.5f}},     // Decal3dFarDrawDistanceScaleFactor
};

// Grass and props scattered on the terrain: their draw distance (their count grows with its square)
constexpr EngineField kVegetationFields[] = {
   {"VisualTerrain", 0x048, FieldType::Float, {0.75f, 1.f, 1.3f, 2.f}, {2.5f, 3.f, 3.5f}}, // MeshScatteringDistanceScaleFactor
};

constexpr QualityOption kQualityOptions[] = {
   {"Reflection Quality", "ReflectionQuality", "More rays and less smearing for the reflections on water, puddles and wet roads (2, then 4 rays per 2x2 pixels where the game traces 1, as far as its buffers allow), and sharper reflections on cars and reflective floors.", kReflectionFields},
   {"Ambient Occlusion", "AmbientOcclusion", "More ambient occlusion samples. For AAO Full.", kAmbientOcclusionFields},
   {"Shadow Quality", "ShadowQuality", "Sharper sun shadows (up to 4096 from 1600 at Ultra), and shadows from farther away.", kShadowFields},
   {"Effects Detail", "EffectsDetail", "Distortion, then transparency and particles, at full resolution instead of half.", kEffectsFields},
   {"Post Process Quality", "PostProcessQuality", "Depth of field at full resolution, and smoother motion blur.", kPostProcessFields},
   {"Geometry Detail", "GeometryDetail", "Detailed models and distant buildings from farther away.", kGeometryFields},
   {"Terrain Quality", "TerrainQuality", "Detailed terrain and its decals from farther away.", kTerrainFields},
   {"Vegetation Detail", "VegetationDetail", "Grass and props from farther away.", kVegetationFields},
};
constexpr size_t kQualityOptionCount = std::size(kQualityOptions);
constexpr size_t kReflectionQualityOption = 0; // Its tiers also patch the screen space reflections ("SsrRays", "SsrHistory")
