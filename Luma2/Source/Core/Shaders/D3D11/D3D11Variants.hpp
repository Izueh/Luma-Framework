#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>

#include <d3d11.h>
#include <wrl/client.h>

#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/Shaders.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Shaders/ShaderVariants.hpp"

// The variant objects of each replaced game shader hash and device, one per source, swapped in at bind on every stage. Owned by
// the device's state and released with the device; objects of the same hash share them.
namespace Luma {
namespace Shaders {
namespace Variants {
namespace D3D11 {
// What the game bound per stage on a context, recorded by the one shader bind handler: the shader group of the bound-state cache,
// what draw callbacks are found by, and what the variants running request
struct BoundShaders
{
   // Null for no shader, or one created before Luma tracked it
   std::array<const Database::Shader*, 6> shaders = {};
   // The game's bound shader COM pointer per stage (identity only, even when no variant runs; valid while bound)
   std::array<ID3D11DeviceChild*, 6> game_shaders = {};
   // Where a variant runs: the game's shader it stands for (UseOriginal binds it back), its compiled shader (its requests) and source
   std::array<Microsoft::WRL::ComPtr<ID3D11DeviceChild>, 6> originals;
   std::array<std::shared_ptr<const CompiledShader>, 6> compiled;
   std::array<Source, 6> sources = {};
   StageSet variant_stages;
   StageSet callback_stages; // The shader has a draw callback
};

// The device's variants, empty until its shaders are created
void CreateVariantStore(ID3D11Device* device);
// Called inside shader creation so driver state armed by the game (e.g. NvAPI extn slot) applies
void CreateVariant(ID3D11Device* device, const Database::Shader& shader);
void AttachVariant(ID3D11Device* device, ID3D11DeviceChild* object, bool stream_output);
// The game binds `shader` (null unbinds): its variant goes in its place while Luma is enabled and the variants are loaded, and
// the context's record follows
void SwapInVariant(ID3D11DeviceContext* context, ShaderStage stage, ID3D11DeviceChild*& shader);
// The game's shader back on `stage` in place of its variant, until the game binds another
void UseOriginal(ID3D11DeviceContext* context, ShaderStage stage);
// The context's state went back to the defaults (ClearState, or a command list finished or executed without restoring it)
void ForgetBoundShaders(ID3D11DeviceContext* context);
// The context's record, null for a context without private data
const BoundShaders* GetBoundShaders(ID3D11DeviceContext* context);
// Before a draw or dispatch's events: the resources the patches running on `stages` request.
// A patch whose resource the device doesn't have (a texture that didn't load) gives way to the game's shader for this call. The
// stages where something was bound.
StageSet BindPatchResources(ID3D11DeviceContext* context, StageSet stages);
// Before a draw or dispatch: the resources the variants running on `stages` request, bound where they declared them. The stages
// where something was bound.
StageSet BindRequestedResources(ID3D11DeviceContext* context, StageSet stages);

// Presenting thread, at the device's present: objects for what was published, replaced ones released when unused
void PublishVariants(ID3D11Device* device);
// The game released the device: every variant object is released
void ReleaseVariants(ID3D11Device* device);
uint32_t GetStreamOutputVariants();
} // namespace D3D11
} // namespace Variants
} // namespace Shaders
} // namespace Luma
