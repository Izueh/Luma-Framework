#pragma once

#include <Windows.h>
#include <array>
#include <concepts>
#include <cstdint>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <span>
#include <string_view>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Hooks/D3D11Functions.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Common/Api.hpp"
#include "Common/Device.hpp"
#include "Common/Math.hpp"
#include "Compatibility/Compatibility.hpp"
#include "Display/Display.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Draw/Draw.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/SuperResolution/SuperResolution.hpp"
#include "Resources/Resources.hpp"
#include "Notifications/Notifications.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/Shaders.hpp"

namespace Luma {

struct DeviceData;

namespace Game {

enum class DrawResult : uint8_t
{
   None, // The game's call runs, with what the callback changed
   Skip, // The game's call doesn't run
   Replaced, // The callback drew in its place (RunOriginal draws the game's call with other bindings): the game's call doesn't run
};

struct SwapchainDesc
{
   Api api = Api::D3D11; // The device or queue that creates it
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT buffer_count = 0;
   UINT flags = 0;
   // Kept by a resize, which ignores changes to them
   DXGI_SWAP_EFFECT swap_effect = DXGI_SWAP_EFFECT_DISCARD;
   UINT sample_count = 1;
   bool windowed = true;
   // ResizeBuffers: the format and count are the swapchain's current ones where the game kept them (zero or unknown)
   bool resize = false;
};

// Init only: registration requests hooks. Callbacks are untracked and observe-only unless documented otherwise.
struct Events
{
   // After Core's objects on the device and the GameDeviceData are created
   void (*on_init_device)(DeviceData& device_data) = nullptr;
   // The game released its last reference. First, while Core's objects are still valid; the GameDeviceData is destroyed after.
   void (*on_destroy_device)(DeviceData& device_data) = nullptr;
   // At each creation and resize, before Core's own changes: may edit the desc. Not on Vulkan.
   void (*on_create_swapchain)(SwapchainDesc& desc) = nullptr;
   // At the end of a creation and of each resize, the device's output resolution already set. The swapchain is null on Vulkan.
   void (*on_init_swapchain)(DeviceData& device_data, IDXGISwapChain* swapchain, bool resize) = nullptr;
   // Before per-device present work, display update, composition, overlay and LumaSettings publication, so the callback can contribute to the frame being composed and reset per-frame state. The swapchain is null on Vulkan.
   void (*on_present)(DeviceData& device_data, IDXGISwapChain* swapchain) = nullptr;
   // After Core's own work on a present that succeeded, on the presenting thread. Not on Vulkan.
   void (*on_post_present)(DeviceData& device_data, IDXGISwapChain* swapchain) = nullptr;
   // Before Core forgets the swapchain. Not on Vulkan.
   void (*on_destroy_swapchain)(IDXGISwapChain* swapchain) = nullptr;

   // The overlay, on the presenting thread while the part is shown: drawn with UI::Widgets. Plain settings go through the registry instead.
   void (*on_draw_settings)(DeviceData& device_data) = nullptr; // Below the registry's settings
   void (*on_draw_info)(DeviceData& device_data) = nullptr; // In the Info tab (Development and Test) or above About
   void (*on_draw_about)(DeviceData& device_data) = nullptr; // Above the credits
   void (*on_draw_development)(DeviceData& device_data) = nullptr; // Development builds only
};

namespace D3D11 {

// The arguments `function` doesn't take are zero
struct DrawCall
{
   Hooks::D3D11::Function function;
   UINT vertex_or_index_count = 0;
   UINT instance_count = 0;
   UINT start_vertex_or_index = 0;
   INT base_vertex = 0;
   UINT start_instance = 0;
   ID3D11Buffer* arguments = nullptr; // Indirect draws
   UINT arguments_offset = 0;
};

struct DispatchCall
{
   UINT x = 0;
   UINT y = 0;
   UINT z = 0;
   ID3D11Buffer* arguments = nullptr;
   UINT arguments_offset = 0;
};

struct Call
{
   ID3D11Device* device = nullptr;
   ID3D11DeviceContext* context = nullptr;
   DeviceData* device_data = nullptr;
   const DrawCall* draw = nullptr; // Null for a dispatch
   const DispatchCall* dispatch = nullptr; // Null for a draw
   // The game's shader bound per stage (ShaderStage order), 0 where none is or for one Luma didn't see created
   std::array<uint32_t, 6> hashes = {};
   Shaders::StageSet variant_stages;
};

using DrawCallback = DrawResult (*)(const Call& call);

// `callback` runs for a call with any of `hashes` bound. The hashes must outlive Luma (static arrays).
struct ShaderDraw
{
   std::span<const uint32_t> hashes;
   DrawCallback callback = nullptr;
};

// Callbacks receive real API objects, not Luma's proxies.
struct Events
{
   // After Core tracked it. `hash` is the game's bytecode's: shaders are changed through variants, never here.
   void (*on_create_shader)(ID3D11Device* device, ShaderStage stage, uint32_t hash, std::span<const uint8_t> bytecode, ID3D11DeviceChild* shader) = nullptr;

   // Resources, views and state objects. An on_create_* runs before Core and may edit the desc (Core sees the edit), an on_init_*
   // after Core with the effective object (Luma's mirror if Core replaced it while swapping, else the game's original)
   void (*on_create_buffer)(ID3D11Device* device, D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA*& initial_data) = nullptr;
   void (*on_init_buffer)(ID3D11Device* device, const D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Buffer* buffer) = nullptr;
   void (*on_create_texture_2d)(ID3D11Device* device, D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*& initial_data) = nullptr;
   void (*on_init_texture_2d)(ID3D11Device* device, const D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture2D* texture) = nullptr;
   // Buffers and textures of every dimension
   void (*on_resource_destroyed)(ID3D11Device* device, const ID3D11Resource* resource) = nullptr;
   // A null desc is the game's null one
   void (*on_init_shader_resource_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc, ID3D11ShaderResourceView* view) = nullptr;
   void (*on_init_render_target_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_RENDER_TARGET_VIEW_DESC1* desc, ID3D11RenderTargetView* view) = nullptr;
   void (*on_init_unordered_access_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ID3D11UnorderedAccessView* view) = nullptr;
   void (*on_init_depth_stencil_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView* view) = nullptr;
   void (*on_view_destroyed)(ID3D11Device* device, const ID3D11View* view) = nullptr;
   // Before Core's sampler mirror: may edit the desc
   void (*on_create_sampler_state)(ID3D11Device* device, D3D11_SAMPLER_DESC& desc) = nullptr;
   // CreateBlendState is reported as a DESC1 with logic ops disabled
   void (*on_create_blend_state)(ID3D11Device* device, D3D11_BLEND_DESC1& desc) = nullptr;

   // Render target binds, after Core swaps in mirrors (so the event sees the effective views): may edit the arrays (copies of the game's;
   // null when the game keeps the bound ones, D3D11_KEEP_*). True skips the bind.
   bool (*on_bind_render_targets)(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView*& depth_stencil) = nullptr;
   bool (*on_bind_render_targets_and_unordered_access_views)(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views,
      ID3D11DepthStencilView*& depth_stencil, UINT uav_start, UINT uav_count, ID3D11UnorderedAccessView** uavs, const UINT* initial_counts) = nullptr;
   // Observe-only state binds (after Core records them, except constant buffers, reported first)
   // Before Core records them. May edit the copies of the arrays; `first_constant` and `num_constants` are null for the non-1 functions
   // (and for a game's null ranges), copies of the game's for *SetConstantBuffers1
   void (*on_bind_constant_buffers)(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11Buffer** buffers, UINT* first_constant,
      UINT* num_constants) = nullptr;
   void (*on_bind_viewports)(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports) = nullptr;
   void (*on_bind_scissor_rects)(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects) = nullptr;
   void (*on_bind_blend_state)(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT blend_factor[4], UINT sample_mask) = nullptr;
   void (*on_bind_depth_stencil_state)(ID3D11DeviceContext* context, ID3D11DepthStencilState* state, UINT stencil_ref) = nullptr;
   void (*on_bind_vertex_buffers)(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11Buffer* const* buffers, const UINT* strides, const UINT* offsets) = nullptr;
   void (*on_bind_index_buffer)(ID3D11DeviceContext* context, ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset) = nullptr;
   // After Core forgot what it recorded
   void (*on_clear_state)(ID3D11DeviceContext* context) = nullptr;

   // CPU writes, copies and clears (on_map and on_unmapped after the call). Copies, resolves and clears receive the effective
   // (mirror-resolved) resources/views while swapping, before Core issues its redirected call. True skips the call.
   void (*on_map)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE& mapped) = nullptr;
   bool (*on_unmap)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource) = nullptr;
   // After the original returned (the mapped memory is gone)
   void (*on_unmapped)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource) = nullptr;
   // `copy_flags` is only set by UpdateSubresource1
   bool (*on_update_subresource)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box, const void* data,
      UINT row_pitch, UINT depth_pitch, UINT copy_flags) = nullptr;
   bool (*on_copy_resource)(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source) = nullptr;
   // A whole-subresource copy has no box, as the game passed it
   bool (*on_copy_subresource_region)(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, UINT x, UINT y, UINT z,
      ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* box, UINT copy_flags) = nullptr;
   bool (*on_copy_structure_count)(ID3D11DeviceContext* context, ID3D11Buffer* destination, UINT destination_offset, ID3D11UnorderedAccessView* source) = nullptr;
   bool (*on_resolve_subresource)(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, ID3D11Resource* source,
      UINT source_subresource, DXGI_FORMAT format) = nullptr;
   bool (*on_clear_render_target_view)(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const FLOAT color[4]) = nullptr;
   bool (*on_clear_depth_stencil_view)(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil) = nullptr;
   // Not reported as a render target clear, even on a render target view
   bool (*on_clear_view)(ID3D11DeviceContext* context, ID3D11View* view, const FLOAT color[4], const D3D11_RECT* rects, UINT rect_count) = nullptr;

   // Draws and dispatches, before the game's call and before the variants' requests are bound (they're bound after the events, only when they all return None). A result can skip or replace the call. Their own calls aren't hooked or traced, so they restore what later draws would see. None while Luma is off.
   // on_variant_draw runs first, only for a call with a variant bound (`variant_stages`): the other events run only if it returns None.
   DrawResult (*on_variant_draw)(const Call& call) = nullptr;
   // By the hash of a shader bound on any stage (pixel first, then vertex, geometry, hull, domain, compute). One callback per hash, the
   // last one listed.
   std::vector<ShaderDraw> on_shader_draw;
   // For each call no on_shader_draw callback took
   DrawResult (*on_draw_or_dispatch)(const Call& call) = nullptr;

   void (*on_init_deferred_context)(ID3D11Device* device, ID3D11DeviceContext* context) = nullptr;
   void (*on_deferred_context_destroyed)(ID3D11Device* device, const ID3D11DeviceContext* context) = nullptr;
   // After Core's handling
   void (*on_finish_command_list)(ID3D11DeviceContext* context, BOOL restore, ID3D11CommandList* command_list) = nullptr;
   // Before Core's handling, so the game can run its own lists first. True skips the execution.
   bool (*on_execute_command_list)(ID3D11DeviceContext* context, ID3D11CommandList* command_list, BOOL restore) = nullptr;
};

} // namespace D3D11

namespace D3D12 {

enum class DrawFunction : uint8_t
{
   DrawInstanced,
   DrawIndexedInstanced,
   DispatchMesh,
   ExecuteIndirect, // Draws of a graphics pipeline
};

struct IndirectArguments
{
   ID3D12CommandSignature* signature = nullptr;
   UINT max_count = 0;
   ID3D12Resource* arguments = nullptr;
   UINT64 arguments_offset = 0;
   ID3D12Resource* count_buffer = nullptr;
   UINT64 count_offset = 0;
};

struct DrawCall
{
   DrawFunction function = DrawFunction::DrawInstanced;
   UINT vertex_or_index_count = 0;
   UINT instance_count = 0;
   UINT start_vertex_or_index = 0;
   INT base_vertex = 0;
   UINT start_instance = 0;
   std::array<UINT, 3> mesh_groups = {}; // DispatchMesh
   IndirectArguments indirect;
};

struct DispatchCall
{
   UINT x = 0;
   UINT y = 0;
   UINT z = 0;
   bool indirect_call = false; // ExecuteIndirect with a compute pipeline bound
   IndirectArguments indirect;
};

// A draw or a dispatch of the game, as its draw events get it. D3D12 bakes the shaders into a pipeline: `pipeline` is the game's
// (bound by the game, the variant runs in its place), null for a state object or one Luma didn't see created.
struct Call
{
   ID3D12Device* device = nullptr;
   ID3D12GraphicsCommandList* command_list = nullptr;
   DeviceData* device_data = nullptr;
   const DrawCall* draw = nullptr; // Null for a dispatch
   const DispatchCall* dispatch = nullptr; // Null for a draw
   ID3D12PipelineState* pipeline = nullptr;
   // The game's shader per stage (ShaderStage order), 0 where the pipeline has none
   std::array<uint32_t, Shaders::STAGE_COUNT> hashes = {};
   Shaders::StageSet variant_stages;
};

using DrawCallback = DrawResult (*)(const Call& call);

// Matches any listed hash; the hash array must outlive Luma.
struct ShaderDraw
{
   std::span<const uint32_t> hashes;
   DrawCallback callback = nullptr;
};

enum class CopyFunction : uint8_t
{
   CopyResource,
   CopyTextureRegion,
   CopyBufferRegion,
   ResolveSubresource,
};

// A copy of the game's with its function's arguments. The ones the function doesn't take are zero or null.
struct CopyCall
{
   CopyFunction function = CopyFunction::CopyResource;
   ID3D12Resource* destination = nullptr;
   ID3D12Resource* source = nullptr;
   const D3D12_TEXTURE_COPY_LOCATION* destination_location = nullptr; // CopyTextureRegion
   const D3D12_TEXTURE_COPY_LOCATION* source_location = nullptr;
   UINT x = 0;
   UINT y = 0;
   UINT z = 0;
   const D3D12_BOX* box = nullptr;
   UINT destination_subresource = 0; // ResolveSubresource
   UINT source_subresource = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT64 destination_offset = 0; // CopyBufferRegion
   UINT64 source_offset = 0;
   UINT64 size = 0;
};

struct Events
{
   // After Core tracked a pipeline's stage bytecode. `hash` is the game's bytecode's: shaders are changed through variants, never here.
   void (*on_create_shader)(ID3D12Device* device, ShaderStage stage, uint32_t hash, std::span<const uint8_t> bytecode) = nullptr;

   // Right after the shared on_present, for a game that submits work on the presenting queue
   void (*on_present)(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue) = nullptr;

   // Draws, dispatches and ExecuteIndirect on the game's command lists (bundles included), as D3D11's: before the game's call, the variants' requests bound after them when all return None. Their own list calls aren't hooked or traced. None while Luma is off.
   DrawResult (*on_variant_draw)(const Call& call) = nullptr;
   // By the hash of a shader of the bound pipeline (mesh and amplification after vertex)
   std::vector<ShaderDraw> on_shader_draw;
   DrawResult (*on_draw_or_dispatch)(const Call& call) = nullptr;

   // After the original Map succeeds, with the pointer it returned. Not for middleware's calls.
   void (*on_map)(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* read_range, void* data) = nullptr;
   // Before the original Unmap
   void (*on_unmap)(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* written_range) = nullptr;
   // Before Core's mirrors and pool handling. True skips the game's copy or resolve.
   bool (*on_copy)(ID3D12GraphicsCommandList* command_list, const CopyCall& call) = nullptr;
   // The game's barriers, before Core adds its own
   void (*on_resource_barrier)(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) = nullptr;
   // The game's root binds, before the call. `compute` is the compute root signature.
   void (*on_set_root_cbv)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) = nullptr;
   void (*on_set_root_srv)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) = nullptr;
   void (*on_set_root_uav)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) = nullptr;
   void (*on_set_root_constants)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, UINT count, const void* values, UINT offset) = nullptr;
   void (*on_set_root_descriptor_table)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table) = nullptr;
};

} // namespace D3D12

// Each call replaces the events of the same type set before
void SetEvents(const Events& events);
void SetEvents(const D3D11::Events& events);
void SetEvents(const D3D12::Events& events);
} // namespace Game
} // namespace Luma

// "name"_h, how Luma's resources and shaders are named in the calls below
#include "Utils/Hash.hpp"

namespace Luma {
namespace Game {

struct Link
{
   std::string_view label;
   std::string_view url;
};

// How far the mod is, shown in About. Publishing builds warn about the last two at start.
enum class DevelopmentState : uint8_t
{
   Finished,
   Playable,
   WorkInProgress,
   NonFunctional,
};

constexpr std::string_view GetName(DevelopmentState state)
{
   switch (state)
   {
   case DevelopmentState::Finished: return "Finished";
   case DevelopmentState::Playable: return "Playable";
   case DevelopmentState::WorkInProgress: return "Work in Progress";
   case DevelopmentState::NonFunctional: return "Non Functional";
   }
   return "?";
}

struct Info
{
   // Shown in the overlay's footer. Must outlive Luma (string literals, static arrays).
   std::string_view name;
   std::string_view version;
   // What the mod does and who made it, at the top of the About section
   std::string_view description;
   std::span<const std::string_view> credits;
   std::span<const Link> links;
   DevelopmentState state = DevelopmentState::Finished;
};

// For a game that defines `struct Luma::Game::GameDeviceData`. Created with each device before Core's objects, destroyed after
// on_destroy_device.
struct GameDeviceDataType
{
   GameDeviceData* (*create)() = nullptr;
   void (*destroy)(GameDeviceData* data) = nullptr;

   // A template, so it's compiled where the game's definition is visible
   template <typename T>
      requires std::same_as<T, GameDeviceData>
   static GameDeviceDataType Of()
   {
      return {[]() -> GameDeviceData* { return new T(); }, [](GameDeviceData* data) { delete static_cast<T*>(data); }};
   }
};

// Fixed for the process: anything changed at runtime is a setting instead
struct Options
{
   // The LumaData writer runs at every draw with a Luma shader; LumaData uploads only when its bytes changed
   Resources::LumaCBuffers::Options cbuffers;
   // The bound-state cache's groups
   Draw::Options draw;
   // Where Luma's own bindings go (D3D12's register space), and its D3D12 static samplers
   Resources::Bindings::Options bindings;
   // The .dds files of the Textures folders, as Resources::Database entries
   Resources::Textures::Options textures;
   // Register Core SMAA shaders and LUTs. D3D12 uses Luma's static clamp samplers.
   bool smaa = false;
   // Register the Core XeGTAO and GTVBAO passes. Scratch textures are created on the first Draw.
   bool xegtao = false;
   // Register Core bloom shaders. Allocate the pyramid on first use.
   bool bloom = false;
   // The game's anisotropic samplers get Luma's mirrors (16x, SR's LOD bias)
   Resources::Samplers::Options samplers;
   // Indirect mirror propagation across copies, draws and shader-hash seeds
   Resources::Chains::Options chains;
   // Resolution scaling for mirrors, viewports, scissors and copies
   Resources::Scaling::Options scaling;
   // D3D12 committed buffer pooling and time-budgeted deferred destruction (opt-in)
   Resources::Pool::Options resource_pool;
   // The game's own bytecode patches (recipes are files in the Recipes folder)
   Shaders::Patching::Options patching;
   // How Luma presents: Mirror (the game draws to Luma's buffers) or in place, the HDR output mode, borderless
   Display::Swapchain::Options swapchain;
   // Default display composition pipeline space and gamma/gamut/UI parameters (written to LumaSettings.DisplayComposition)
   Display::Composition::Options composition;
   Effects::SR::Options sr;
   // Luma's own Frame Generation (DLSS-G, XeSS-FG, FSR FG); reads the Scene inputs SR reads, optional HUDless
   Effects::FG::Options fg;
   // Compatibility with SR and FG that ship with the game (Direct NGX, Streamline, native FSR, native XeSS / XeSS-FG)
   Compatibility::Options compatibility;
   GameDeviceDataType device_data;
   // The default of the Luma.System.SilentAsserts setting
   Notifications::Options notifications;
   // Only these APIs are hooked: a device or swapchain of another is left to the game
   ApiSet supported_apis = {Api::D3D11, Api::D3D12};
};

// Implemented by the game. Under the loader lock: declarations only (no dll loads, threads or API objects).
void Init();

void SetInfo(const Info& info);

// Once, in Init. A second call is ignored.
void SetOptions(const Options& options);
} // namespace Game
} // namespace Luma
