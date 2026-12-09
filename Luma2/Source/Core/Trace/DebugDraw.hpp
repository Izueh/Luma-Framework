#pragma once

#if DEVELOPMENT
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <d3d11.h>
#include <d3d12.h>

#include "Common/ShaderStage.hpp"
#include "Game/GameEvents.hpp"
#include "Shaders/ShaderStages.hpp"

// Live texture debug draw: snapshots a selected game texture on the GPU and binds it to Luma_DisplayComposition.hlsl (t2..t8)
// with CustomData2 (display flags + texture dimension bits) and CustomData3 (mip level). Development builds only.
namespace Luma {
namespace Trace {
namespace DebugDraw {
enum class ViewMode : uint32_t
{
   Resource, // Direct resource address (ResourcesPanel or non-shader events; Luma 1.0 "Custom")
   RenderTarget,
   ShaderResource,
   UnorderedAccess,
   Depth,
   Stencil,
};

struct PassTarget
{
   // API-agnostic pass hash: D3D12 64-bit PSO hash, or D3D11 32-bit shader hash (0 for Luma passes or manual shader-hash-only mode)
   uint64_t hash = 0;
   // Primary 32-bit shader hash (used for display and manual 8-hex-digit hash targeting)
   uint32_t shader_hash = 0;
   // Exact native COM object (ID3D11DeviceChild* in D3D11, ID3D12PipelineState* in D3D12) for Heavy Rain / exact-object matching
   uintptr_t native_object = 0;
   ShaderStage stage = ShaderStage::Pixel;
   std::string luma_pass; // Non-empty for Luma passes (event.name)
   int32_t instance = -1; // 0-based call index of this shader/pass in the frame, or -1 for all/last instance (matching 1.0)
   uint32_t thread_id = 0; // Optional recording thread filter (0 = any thread)
   ViewMode mode = ViewMode::RenderTarget;
   uint32_t slot = 0;
   uint32_t mip = 0;

   bool operator==(const PassTarget&) const = default;

   bool SamePass(const PassTarget& other) const
   {
      const bool same_hash = (hash != 0 && other.hash != 0) ? (hash == other.hash) : (shader_hash == other.shader_hash);
      return same_hash && stage == other.stage && luma_pass == other.luma_pass && (instance < 0 || other.instance < 0 || instance == other.instance);
   }
};

struct Options
{
   // Defaults match Luma 1.0: Fullscreen | BackgroundPassthrough | Tonemap | AutoGamma
   bool fullscreen = true;
   bool render_resolution_scale = false;
   bool show_alpha = false;
   bool premultiply_alpha = false;
   bool invert_colors = false;
   bool linear_to_gamma = false;
   bool gamma_to_linear = false;
   bool flip_y = false;
   bool do_abs = false;
   bool do_saturate = false;
   bool red_only = false;
   bool background_passthrough = true;
   bool zoom_4x = false;
   bool bilinear = false;
   bool tonemap = true;
   bool srgb = false;
   bool uv_to_pixel_space = false;
   bool denormalize = false;
   int32_t mip_level = 0;

   // Luma 1.0 parity controls
   bool auto_gamma = true;
   // Is it persistent or not (in case the target texture stopped being found on newer frames)
   bool auto_clear_texture = false;
   // Allows freezing the inputs/state of this pass, allowing you to edit the shader and see the results live (D3D11)
   bool freeze_inputs = false;
   // Allows disabling HW blends so we can debug the raw pixel shader output (D3D11)
   bool disable_blends = false;
   // Whether we print the debugging of the original or replaced pass (D3D11)
   bool replaced_pass = false;
   // Match exact native COM shader/PSO object in addition to hash (for games where multiple objects share one hash)
   bool match_native_object = false;
   // Filter target instances by thread, which would hopefully reliably match the command lists, over multiple frames (off by default)
   bool filter_by_thread = false;
};

struct SnapshotInfo
{
   bool valid = false;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // The view format, not the texture format
   std::array<uint32_t, 4> size = {}; // width, height, depth/array, mips
};

// D3D11 pre-draw state captured before draw callbacks (for FreezeInputs, DisableBlends, and ReplacedPass readback)
struct D3D11DrawGuard
{
   bool matched = false;
   bool is_dispatch = false;
   bool disabled_blends = false;
   bool replaced = false;
   std::shared_ptr<void> pre_draw_state;
   std::shared_ptr<void> saved_blend_state;
};

// Targeting and lifecycle
// Relaxed atomic check for hot draw paths
bool IsActive();
// Direct resource-address targeting (ResourcesPanel, Copy/Clear/CPU events)
void SetTarget(std::string resource_id);
std::string GetTarget();
// Pass + instance + view targeting (matches Luma 1.0 Trace behavior, using API-agnostic pipeline/shader hash)
void SetPassTarget(PassTarget target);
// Manual 32-bit shader hash targeting (matches any PSO/object with that hash, like Luma 1.0's hash input box)
void SetShaderHashTarget(uint32_t shader_hash, ShaderStage stage = ShaderStage::Pixel);
std::optional<PassTarget> GetPassTarget();
bool IsPassTarget(const PassTarget& target);
bool IsSamePass(const PassTarget& target);
// Last view mode/slot used by SetPassTarget (for magnifier quick-browse across passes)
ViewMode GetLastViewMode();
uint32_t GetLastViewSlot();
std::string DescribeTarget();
SnapshotInfo GetSnapshotInfo();
void Clear();
// Resets per-frame submission instance counter on Present
void ResetFrame();

// Display options
Options GetOptions();
void SetOptions(const Options& options);
// Packs Options + texture dimension bits into LumaData.CustomData2 for Luma_DisplayComposition.hlsl
uint32_t PackFlags(const Options& options, uint32_t dimension_bits);
// Applies bind-time adjustments (AutoGamma and disabling Tonemap when saturating or viewing non-float formats)
Options ResolveBindOptions(const Options& options, DXGI_FORMAT view_format);

// D3D11 capture, command-list tracking, and bind
// Snapshots `resource` if its address matches the target (or its mirror)
void CaptureD3D11(ID3D11DeviceContext* context, ID3D11Resource* resource);
// Called before game draw callbacks to apply FreezeInputs / DisableBlends and cache pre-draw state for ReplacedPass
D3D11DrawGuard BeginCallD3D11(ID3D11DeviceContext* context, Shaders::StageSet stages, bool is_dispatch);
// Snapshots the target view on a game draw/dispatch (pass-instance mode or resource-address fallback)
bool CaptureCallD3D11(const Game::D3D11::Call& call, Shaders::StageSet stages, bool handled, const D3D11DrawGuard& guard = {});
// Deferred command list tracking: transfers candidate snapshots on FinishCommandList and resolves them in submission order on ExecuteCommandList
void FinishCommandListD3D11(ID3D11DeviceContext* context, ID3D11CommandList* command_list);
void ExecuteCommandListD3D11(ID3D11DeviceContext* context, ID3D11CommandList* command_list);
// Snapshots the target view on a Luma pass
void CaptureLumaPassD3D11(ID3D11DeviceContext* context, std::string_view pass_name);
// Snapshots an SR pass input or output texture
void CaptureSrPassD3D11(ID3D11DeviceContext* context, std::string_view pass_name, ID3D11Resource* color, ID3D11Resource* depth,
   ID3D11Resource* motion_vectors, ID3D11Resource* exposure, ID3D11Resource* reactive, ID3D11Resource* transparency, ID3D11Resource* output);
// Scans bound render targets, depth, SRVs and UAVs on `context` and snapshots if any matches
void CaptureBoundD3D11(ID3D11DeviceContext* context);
// Binds the snapshot SRV into t2..t8 and sets CustomData2/CustomData3
bool BindD3D11(ID3D11DeviceContext* context, uint32_t& custom_data_2, float& custom_data_3);
void ReleaseD3D11(const ID3D11Device* device);

// D3D12 capture, command-list tracking, and bind
// Snapshots `resource` (currently in `current_state`) if its address matches the target
void CaptureD3D12(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES current_state);
// Snapshots the target view on a game draw/dispatch (pass-instance mode or resource-address fallback)
bool CaptureCallD3D12(const Game::D3D12::Call& call, Shaders::StageSet stages, bool handled);
// Command list tracking: clears candidate snapshots on Reset and resolves them in GPU submission order on ExecuteCommandLists
void ResetCommandListD3D12(ID3D12GraphicsCommandList* command_list);
void ExecuteCommandListsD3D12(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists);
// Snapshots an SR pass input or output texture
void CaptureSrPassD3D12(ID3D12GraphicsCommandList* command_list, std::string_view pass_name, ID3D12Resource* color, ID3D12Resource* depth,
   ID3D12Resource* motion_vectors, ID3D12Resource* exposure, ID3D12Resource* reactive, ID3D12Resource* transparency, ID3D12Resource* output);
// Writes the snapshot SRV into the composition descriptor table (t2..t8) and sets CustomData2/CustomData3
bool BindD3D12(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE table_start, uint32_t view_increment, uint32_t& custom_data_2, float& custom_data_3);
void ReleaseD3D12(const ID3D12Device* device);
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
