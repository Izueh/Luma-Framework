#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <d3d12.h>

#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Shaders/ShaderVariants.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace D3D12 {

struct Built
{
   std::array<std::shared_ptr<const CompiledShader>, STAGE_COUNT> compiled; // Null for the game's stage
   std::array<Source, STAGE_COUNT> sources = {};
   StageSet variant_stages;
   bool compute = false;
   std::vector<uint32_t> entries;
   // Its layout of Luma's texture table (Resources::Database::D3D12::RegisterTable), UINT32_MAX when it reads no texture
   uint32_t table = UINT32_MAX;
   bool textures = false; // Reads Luma's textures: it can't run without its table
   IUnknown* object = nullptr; // The variant pipeline, to compare only
};

// What the list runs: the game's pipeline it bound (null for none, or a state object) and its record, and the variant in its place
struct BoundPipeline
{
   ID3D12PipelineState* game = nullptr;
   const Database::D3D12::Pipeline* tracked = nullptr; // Null for one Luma didn't see created
   const Built* built = nullptr; // Null when the game's pipeline runs
};

struct Stats
{
   uint32_t pipelines = 0; // With a desc copy
   uint32_t ready = 0;
   uint32_t pending = 0;
   uint32_t failed = 0;
   uint32_t format_variants = 0;
   uint32_t warmed_format_variants = 0;
   uint32_t draws_without_desc = 0;
};

// ---- Pipeline creation and variant attachment ----

// Whether a pipeline's desc is copied at its creation: always in Development (files can be added while the game runs), otherwise
// when a stage has a replacement file
bool NeedsDescCopy(const Database::D3D12::PipelineDesc& desc);
// After Database::D3D12::TrackPipeline: the pipeline gets its variant when one is chosen
void AttachVariants(ID3D12PipelineState* pipeline, const Database::D3D12::Pipeline& tracked);

// ---- Command-list bind, restore and format variants ----

// The game binds `pipeline` (null unbinds): its variant goes in its place while Luma is enabled and the variants are loaded, and
// the list's record follows
void SwapInVariant(ID3D12GraphicsCommandList* command_list, ID3D12PipelineState*& pipeline);
// The list was reset, or bound a state object: no variant is bound
void ForgetBound(ID3D12GraphicsCommandList* command_list);
// The variant bound on the list, null for none. Valid until the list's next bind.
const Built* GetBound(ID3D12GraphicsCommandList* command_list);

BoundPipeline GetBoundPipeline(ID3D12GraphicsCommandList* command_list);
void RestorePipeline(ID3D12GraphicsCommandList* command_list);
void SetTargetFormats(ID3D12GraphicsCommandList* command_list, const Database::D3D12::TargetFormats& formats);
void BindFormatVariant(ID3D12GraphicsCommandList* command_list);

// ---- Frame update and stats ----

// Presenting thread
void UpdateVariants();

// Any thread
Stats GetStats();
} // namespace D3D12
} // namespace Variants
} // namespace Shaders
} // namespace Luma
