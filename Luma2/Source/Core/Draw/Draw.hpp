#pragma once

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <d3d12.h>
#include <optional>
#include <string_view>
#include <vector>
#include <wrl/client.h>

#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Resources/Resources.hpp"
#include "Common/Math.hpp"

namespace Luma {
namespace Game {
namespace D3D11 {

struct Call;
} // namespace D3D11
} // namespace Game
} // namespace Luma

namespace Luma {
namespace Game {
namespace D3D12 {

struct Call;
} // namespace D3D12
} // namespace Game
} // namespace Luma

namespace Luma {
namespace Draw {

struct Range
{
   uint32_t first = 0;
   uint32_t count = 0;
};

struct StateMask
{
   Shaders::StageSet shaders;
   Shaders::StageSet shader_resources;
   Range shader_resource_slots = {0, 128};
   Shaders::StageSet constant_buffers;
   Range constant_buffer_slots = {0, 14};
   Shaders::StageSet samplers;
   Range sampler_slots = {0, 16};
   // The pixel stage is the output merger's (saved with the targets), the compute stage is the compute shader's
   Shaders::StageSet unordered_access;
   bool targets = false; // Render targets and depth stencil
   bool blend = false;
   bool depth = false; // The depth stencil state and stencil reference
   bool rasterizer = false;
   bool viewports = false; // And scissor rects
   bool input_assembler = false; // Topology and input layout
   bool input_buffers = false; // Vertex and index buffers
};

// Views and buffers aren't in it: the API unbinds them on its own (a resource bound as an output leaves the input slots it was in), which a record would miss. The shaders bound per stage are Variants' record.
struct Options
{
   bool viewports = false; // And scissor rects
   bool blend = false;
   bool depth = false;

   // D3D11 compatibility. Engines and other mods may read back and rebind state Luma changed.
   bool pipeline_state_readback = false;
   bool preserve_class_instances = false; // Dynamic shader linkage across shader restores

   bool Any() const { return viewports || blend || depth; }
};

inline constexpr Shaders::StageSet VERTEX_AND_PIXEL = {ShaderStage::Vertex, ShaderStage::Pixel};
inline constexpr Shaders::StageSet VERTEX_GEOMETRY_AND_PIXEL = {ShaderStage::Vertex, ShaderStage::Geometry, ShaderStage::Pixel};
inline constexpr Shaders::StageSet PIXEL = {ShaderStage::Pixel};

// The first 3 pixel shader resources and the first sampler, no unordered access views
inline constexpr StateMask SIMPLE_GRAPHICS = {.shaders = VERTEX_AND_PIXEL,
   .shader_resources = PIXEL,
   .shader_resource_slots = {0, 3},
   .constant_buffers = VERTEX_AND_PIXEL,
   .samplers = PIXEL,
   .sampler_slots = {0, 1},
   .targets = true,
   .blend = true,
   .depth = true,
   .rasterizer = true,
   .viewports = true,
   .input_assembler = true};
inline constexpr StateMask FULL_GRAPHICS = {.shaders = VERTEX_AND_PIXEL,
   .shader_resources = PIXEL,
   .constant_buffers = VERTEX_AND_PIXEL,
   .samplers = PIXEL,
   .unordered_access = PIXEL,
   .targets = true,
   .blend = true,
   .depth = true,
   .rasterizer = true,
   .viewports = true,
   .input_assembler = true};
// FULL_GRAPHICS plus the geometry shader and input assembler vertex/index buffers
inline constexpr StateMask EXTENDED_GRAPHICS = {.shaders = VERTEX_GEOMETRY_AND_PIXEL,
   .shader_resources = PIXEL,
   .constant_buffers = VERTEX_AND_PIXEL,
   .samplers = PIXEL,
   .unordered_access = PIXEL,
   .targets = true,
   .blend = true,
   .depth = true,
   .rasterizer = true,
   .viewports = true,
   .input_assembler = true,
   .input_buffers = true};
inline constexpr StateMask COMPUTE = {.shaders = Shaders::COMPUTE_STAGES,
   .shader_resources = Shaders::COMPUTE_STAGES,
   .constant_buffers = Shaders::COMPUTE_STAGES,
   .samplers = Shaders::COMPUTE_STAGES,
   .unordered_access = Shaders::COMPUTE_STAGES};
// What a fullscreen pixel pass changes, Luma's cbuffers on both of its stages included: the default
inline constexpr StateMask FULLSCREEN_PASS = {.shaders = VERTEX_AND_PIXEL,
   .shader_resources = PIXEL,
   .shader_resource_slots = {0, 1},
   .constant_buffers = VERTEX_AND_PIXEL,
   .samplers = PIXEL,
   .sampler_slots = {0, 1},
   .targets = true,
   .blend = true,
   .depth = true,
   .rasterizer = true,
   .viewports = true,
   .input_assembler = true};

// From a draw event: the game's call, with what's bound now (on D3D12, Luma's resources for the variant bound included)
void RunOriginal(const Game::D3D11::Call& call);
void RunOriginal(const Game::D3D12::Call& call);
} // namespace Draw
} // namespace Luma

namespace Luma {
namespace Draw {

struct FullscreenShaders
{
   std::string_view name; // In trace
   uint64_t vertex_shader = 0; // "Copy_VS"_h
   uint64_t pixel_shader = 0;
   Resources::Database::CustomData custom;
};
} // namespace Draw
} // namespace Luma

namespace Luma {
namespace Draw {
namespace D3D11 {

struct StageState
{
   Microsoft::WRL::ComPtr<ID3D11DeviceChild> shader;
   std::vector<Microsoft::WRL::ComPtr<ID3D11ClassInstance>> instances;
   std::vector<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> shader_resources;
   std::vector<Microsoft::WRL::ComPtr<ID3D11Buffer>> constant_buffers;
   std::vector<UINT> first_constants;
   std::vector<UINT> constant_counts;
   std::vector<Microsoft::WRL::ComPtr<ID3D11SamplerState>> samplers;
   std::vector<Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>> unordered_access;
};

struct StateStack
{
   StateMask mask = FULLSCREEN_PASS;
   std::array<StageState, 6> stages;
   std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> render_targets;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth_stencil;
   UINT render_target_count = 0; // Up to the last one bound, the output merger's views start after it
   Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
   std::array<FLOAT, 4> blend_factor = {1.f, 1.f, 1.f, 1.f};
   UINT sample_mask = UINT_MAX;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth;
   UINT stencil_ref = 0;
   Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer;
   std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports = {};
   UINT viewport_count = 0;
   std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissor_rects = {};
   UINT scissor_count = 0;
   D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
   Microsoft::WRL::ComPtr<ID3D11InputLayout> input_layout;
   std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_buffers;
   std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_buffer_strides = {};
   std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_buffer_offsets = {};
   Microsoft::WRL::ComPtr<ID3D11Buffer> index_buffer;
   DXGI_FORMAT index_buffer_format = DXGI_FORMAT_UNKNOWN;
   UINT index_buffer_offset = 0;
};

// A pass drawing over a whole target with Luma's custom shaders: a 4 vertex strip, `source` at t0, `sampler` at s0, Luma's
// cbuffers on both stages (LumaData with `custom`). The state of FULLSCREEN_PASS is saved and restored around it.
struct FullscreenPass
{
   FullscreenShaders shaders;
   ID3D11ShaderResourceView* source = nullptr;
   ID3D11RenderTargetView* target = nullptr;
   ID3D11RenderTargetView* second_target = nullptr; // Optional
   Math::uint2 viewport_origin;
   Math::uint2 viewport_size; // Zero: the whole target
   ID3D11SamplerState* sampler = nullptr; // Optional
   ID3D11BlendState* blend = nullptr; // Null for the default states
   ID3D11DepthStencilState* depth = nullptr;
   // Without alpha the blend factor's alpha is 0
   bool alpha = true;
   // Drawn while Luma is off too: display composition, the only writer of the real back buffer
   bool while_off = false;
   StateMask state_mask = FULLSCREEN_PASS;
};

struct CopyOptions
{
   StateMask state_mask = FULLSCREEN_PASS;
   // Also while Luma is off (copies of textures upgraded in place, which stay upgraded)
   bool while_off = false;
   Math::uint2 viewport_origin;
   Math::uint2 viewport_size; // Zero: the whole target
};

// Inside a Luma scope, as everything Luma calls on a context
void Save(ID3D11DeviceContext* context, StateStack& stack);
void Restore(ID3D11DeviceContext* context, const StateStack& stack);

// Inside a Luma scope. False, drawing nothing, while Luma is off (but `while_off`), a shader isn't compiled or the target isn't a 2D
// texture's.
bool DrawFullscreen(ID3D11DeviceContext* context, const FullscreenPass& pass);
// `source` into the whole of `target`, at the same size (point, "Copy_VS/PS") or another one with the same aspect
// (bilinear, "Scale_VS/PS").
bool Copy(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, CopyOptions options = {});
bool Scale(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, CopyOptions options = {});

// A dispatch of Luma's custom compute shader: `outputs` at u0 onward, the textures it requests and Luma's cbuffers (LumaData with
// `custom`). The compute stage's state is saved and restored around it.
struct ComputePass
{
   std::string_view name; // In trace; unnamed: the shader's name
   uint64_t shader = 0;
   Resources::Database::CustomData custom;
   std::array<ID3D11UnorderedAccessView*, 2> outputs = {};
   Math::uint2 groups;
};

// Inside a Luma scope. False, dispatching nothing, while Luma is off, without an output or when the shader isn't compiled.
bool DispatchCompute(ID3D11DeviceContext* context, const ComputePass& pass);
} // namespace D3D11
} // namespace Draw
} // namespace Luma

namespace Luma {
namespace Draw {
namespace D3D12 {

struct FullscreenTarget
{
   uint64_t entry = 0; // A Resources::Database render target: "name"_h
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// A pass drawing over Luma's managed render targets with the game's extended root signature and bindings, from a draw event
// after the game bound its pipeline. The list's recorded state is restored after it.
struct FullscreenPass
{
   FullscreenShaders shaders; // Unnamed: the pixel shader's name in trace
   FullscreenTarget target;
   FullscreenTarget second_target; // Optional
   Math::uint2 viewport_size;
   // Draws nothing unless both shaders are of this generation (Resources::Database::GetGeneration), for temporal history
   std::optional<uint64_t> expected_generation;
};

struct CopyOptions
{
   UINT destination_subresource = 0;
   UINT source_subresource = 0;
   D3D12_RESOURCE_STATES destination_state = D3D12_RESOURCE_STATE_COPY_DEST;
   D3D12_RESOURCE_STATES source_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
   Math::uint2 viewport_origin;
   Math::uint2 viewport_size; // Zero: the whole target
};

// False, drawing nothing, when a shader isn't compiled, a target isn't registered or the game's root signature isn't known.
bool DrawFullscreen(ID3D12GraphicsCommandList* command_list, const FullscreenPass& pass);

// A dispatch of Luma's custom compute shader with Luma's own extended root signature: `outputs` (managed textures made with
// ALLOW_UNORDERED_ACCESS) at u0 onward, the textures it requests and Luma's cbuffers. The list's recorded state is restored after it.
struct ComputePass
{
   std::string_view name; // In trace; unnamed: the shader's name
   uint64_t shader = 0;
   Resources::Database::CustomData custom;
   std::array<uint64_t, 2> outputs;
   Math::uint2 groups;
   // Dispatches nothing unless the shader is of this generation (Resources::Database::GetGeneration), for temporal history
   std::optional<uint64_t> expected_generation;
};

// False, dispatching nothing, when the shader isn't compiled, an output has no UAV or the bound heap has no Luma tail.
bool DispatchCompute(ID3D12GraphicsCommandList* command_list, const ComputePass& pass);

// `source` into the whole subresource of `destination`, using "Copy_VS/Table_PS" (point) or "Scale_VS/Table_PS" (bilinear).
// Transitions both resources around the draw and restores the list's recorded state.
bool Copy(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, ID3D12Resource* source, const CopyOptions& options = {});
bool Scale(ID3D12GraphicsCommandList* command_list, ID3D12Resource* destination, ID3D12Resource* source, const CopyOptions& options = {});
} // namespace D3D12

using D3D11::Copy;
using D3D12::Copy;

// Compute inputs need SRV binding and outputs UAV binding. In-place operations need typed UAV loads.
// Single-sample, non-array textures. Mips reads and writes UAVs, starting from level zero.
bool SanitizeRGBA(ID3D11DeviceContext* context, ID3D11Texture2D* texture);
bool SanitizeAlpha(ID3D11DeviceContext* context, ID3D11Texture2D* texture);
bool GenerateSanitizedMips(ID3D11DeviceContext* context, ID3D11Texture2D* texture);
bool KarisAverage(ID3D11DeviceContext* context, ID3D11Texture2D* source, ID3D11Texture2D* target);
bool NormalizeLUT3D(ID3D11DeviceContext* context, ID3D11Texture3D* source, ID3D11Texture3D* target);

// Compute helpers require Game::Options::bindings.track_compute, a tracked list and typed resources.
// Keep inputs in NON_PIXEL_SHADER_RESOURCE and outputs in UNORDERED_ACCESS through the call.
// In-place operations need typed UAV loads.
// Single-sample, non-array textures. Mips reads and writes UAVs, starting from level zero.
bool SanitizeRGBA(ID3D12GraphicsCommandList* list, ID3D12Resource* texture);
bool SanitizeAlpha(ID3D12GraphicsCommandList* list, ID3D12Resource* texture);
bool GenerateSanitizedMips(ID3D12GraphicsCommandList* list, ID3D12Resource* texture);
bool KarisAverage(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target);
bool NormalizeLUT3D(ID3D12GraphicsCommandList* list, ID3D12Resource* source, ID3D12Resource* target);
} // namespace Draw
} // namespace Luma
