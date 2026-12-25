#pragma once

#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgiformat.h>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

#include "Utils/Hash.hpp"
#include "Common/Math.hpp"
#include "Common/Device.hpp"
#include "Common/ShaderStage.hpp"
#include "Resources/D3D11/D3D11CBufferReadback.hpp"
#include "Resources/D3D12/D3D12CBufferReadback.hpp"
#include "Resources/ResourceTypes.hpp"

namespace Luma {
namespace Resources {
namespace Bindings {

// Order matches HLSL s0 through s4 in Luma's D3D12 register space.
enum class StaticSampler : uint32_t
{
   PointClamp,
   LinearClamp,
   LinearWrap,
   AnisotropicWrap,
   PointWrap,
};

inline constexpr uint32_t STATIC_SAMPLER_COUNT = uint32_t(StaticSampler::PointWrap) + 1;
} // namespace Bindings

namespace Database {

// What a tag gives the entry's readers (SR in the game's call, FG at present, Luma's shaders). Only the game knows whether it writes
// or moves the resource before a read: it picks per tag. A tag lasts until present.
enum class Tag : uint8_t
{
   // The resource itself. The game keeps its contents until the frame's last read. On D3D12 its state is known only on the list that
   // tagged it: a reader at present (FG) takes a game resource only from a Copy tag (Luma's own texture tagged after a pass is fine).
   Reference,
   // A copy into the entry's own texture (the source's size and format, made again when they change), made at the tag while one of
   // the entry's readers is active. Read until present.
   Copy,
};

// Scene inputs are shared by SR and FG; Sr/Fg inputs have one reader.
namespace Scene {

inline constexpr uint64_t DEPTH = "scene_depth"_h;
inline constexpr uint64_t MOTION_VECTORS = "scene_motion_vectors"_h;
} // namespace Scene

namespace Sr {

inline constexpr uint64_t COLOR = "sr_color"_h;
inline constexpr uint64_t OUTPUT = "sr_output"_h;
inline constexpr uint64_t EXPOSURE = "sr_exposure"_h;
inline constexpr uint64_t REACTIVE = "sr_reactive"_h;
inline constexpr uint64_t TRANSPARENCY = "sr_transparency"_h;
} // namespace Sr

// Optional: FG interpolates the back buffer without them
namespace Fg {

inline constexpr uint64_t HUDLESS = "fg_hudless"_h;
inline constexpr uint64_t UI = "fg_ui"_h;
} // namespace Fg

// What an entry is now (FindResource): this frame's tag, or else Luma's own texture for it. Null without either.
namespace D3D11 {

struct EntryResource
{
   Microsoft::WRL::ComPtr<ID3D11Resource> resource;
   // Tagged since the last present: written this frame
   bool tagged = false;
   // The game's resource (a Reference tag of it), not Luma's texture or a copy
   bool reference = false;
};

// Luma's own texture for an entry (GetTexture, FindTexture) and its views. Its holder keeps it alive, on any thread: Luma may make the
// entry's texture again (another size or format) or invalidate it meanwhile. A Textures-folder file that isn't 2D has no `resource`,
// only `srv`.
struct Texture
{
   Microsoft::WRL::ComPtr<ID3D11Texture2D> resource;
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
   Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
   Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
   // Made by this call: its contents are undefined
   bool created = false;
};
} // namespace D3D11

namespace D3D12 {

struct EntryResource
{
   Microsoft::WRL::ComPtr<ID3D12Resource> resource;
   bool tagged = false;
   bool reference = false;
   // The resource's state: a Reference's on the list that tagged it, Luma's texture's (a copy's included) as tracked now
   D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

// Its views are non-shader-visible descriptors, zero for a usage the texture doesn't have (a Textures-folder file has none: it's bound
// through a shader's requests). A list that uses `resource` keeps it alive with Database::D3D12::ReferenceTexture.
struct Texture
{
   Microsoft::WRL::ComPtr<ID3D12Resource> resource;
   D3D12_CPU_DESCRIPTOR_HANDLE srv = {};
   D3D12_CPU_DESCRIPTOR_HANDLE rtv = {};
   D3D12_CPU_DESCRIPTOR_HANDLE uav = {};
   D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
   // As tracked now: a pass that changes it says so (SetState)
   D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
   bool created = false;
};
} // namespace D3D12

// A pass's values for LumaData (CustomData1 to 4), given to the writers of the entries it requests
struct CustomData
{
   uint32_t custom_data_1 = 0;
   uint32_t custom_data_2 = 0;
   float custom_data_3 = 0.f;
   float custom_data_4 = 0.f;

   friend bool operator==(const CustomData&, const CustomData&) = default;
};

std::optional<uint32_t> RegisterRuntimeTexture(std::string_view name, Invalidation invalidation = Invalidation::SwapchainResize | Invalidation::RenderResolutionChange);

// Changes with every build of Luma's shaders published to the device (a reload): temporal history drawn by older shaders is stale.
// None for an unknown device.
std::optional<uint64_t> GetGeneration(Device device);

// The entries' objects on a device, for the game's draw events. Overloads per API: the argument types pick D3D11's or D3D12's.

// Whether Luma's shader of that name compiled on the device
bool HasShader(ID3D11Device* device, uint64_t name_hash);
// Binds Luma's shader of that name, with the resources it requests (Luma's cbuffers included, LumaData with `custom`). From a draw event,
// inside its Luma scope, Core then binds no variant's requests for that call.
void BindShader(ID3D11DeviceContext* context, uint64_t name_hash, const CustomData& custom = {});
// A tag gives the entry's readers the game's resource bound now, or a copy of it (Tag). The resource, null if nothing is bound.
void TagResource(ID3D11DeviceContext* context, uint64_t name_hash, ID3D11Resource* resource, Tag tag = Tag::Reference);
// Tags the entry's managed texture after a pass writes it.
void TagResource(ID3D11DeviceContext* context, uint64_t name_hash, Tag tag = Tag::Reference);
ID3D11Resource* TagBoundSRV(ID3D11DeviceContext* context, ShaderStage stage, UINT slot, uint64_t name_hash, Tag tag = Tag::Reference);
ID3D11Resource* TagBoundRTV(ID3D11DeviceContext* context, UINT slot, uint64_t name_hash, Tag tag = Tag::Reference);
ID3D11Resource* TagBoundDSV(ID3D11DeviceContext* context, uint64_t name_hash, Tag tag = Tag::Reference);
// Luma's own texture for the entry, made (again when the size or format changes) to what's given, with views for its bind flags. The
// entry is this texture from then on, until a tag. None if it can't be made.
std::optional<D3D11::Texture> GetTexture(ID3D11Device* device, uint64_t name_hash, UINT width, UINT height, DXGI_FORMAT format, UINT bind_flags);
// Luma's own texture for the entry if it has one: made by GetTexture, or a Textures-folder file by its name ("fast_noise"_h, loaded
// with the device).
std::optional<D3D11::Texture> FindTexture(ID3D11Device* device, uint64_t name_hash);
D3D11::EntryResource FindResource(ID3D11Device* device, uint64_t name_hash);
// Cached per-device D3D11 sampler matching Luma's D3D12 static sampler presets.
ID3D11SamplerState* GetSampler(ID3D11Device* device, Bindings::StaticSampler sampler);

// `state` is the resource's on the list where it's tagged: a Reference's readers move it from there and back, a Copy reads it there.
// The bound tags work it out from the binding (a shader resource, a render target, a writable depth stencil) unless given: give it when
// the game's differs (depth read as DEPTH_READ | PIXEL_SHADER_RESOURCE).
void TagResource(ID3D12GraphicsCommandList* command_list, uint64_t name_hash, ID3D12Resource* resource, D3D12_RESOURCE_STATES state, Tag tag = Tag::Reference);
// Tags the entry's managed texture after a pass writes it, using its tracked state.
void TagResource(ID3D12GraphicsCommandList* command_list, uint64_t name_hash, Tag tag = Tag::Reference);
ID3D12Resource* TagBoundSRV(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, uint64_t name_hash, Tag tag = Tag::Reference,
   std::optional<D3D12_RESOURCE_STATES> state = std::nullopt);
ID3D12Resource* TagBoundRTV(ID3D12GraphicsCommandList* command_list, UINT slot, uint64_t name_hash, Tag tag = Tag::Reference,
   std::optional<D3D12_RESOURCE_STATES> state = std::nullopt);
ID3D12Resource* TagBoundDSV(ID3D12GraphicsCommandList* command_list, uint64_t name_hash, Tag tag = Tag::Reference,
   std::optional<D3D12_RESOURCE_STATES> state = std::nullopt);
// `initial_state` is the state of a texture made by the call
std::optional<D3D12::Texture> GetTexture(ID3D12Device* device, uint64_t name_hash, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
   D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON);
std::optional<D3D12::Texture> FindTexture(ID3D12Device* device, uint64_t name_hash);
D3D12::EntryResource FindResource(ID3D12Device* device, uint64_t name_hash);
// The state of Luma's own texture for the entry, after a pass of the caller's moved it
void SetState(ID3D12Device* device, uint64_t name_hash, D3D12_RESOURCE_STATES state);
// The constant buffer bound at `slot` (space 0) of `stage`, read from its mapped upload heap. False if it isn't one Luma can read.
bool ReadBoundCBuffer(ID3D12GraphicsCommandList* command_list, ShaderStage stage, UINT slot, std::span<std::byte> destination);
} // namespace Database
} // namespace Resources
} // namespace Luma

namespace Luma {
namespace Resources {
namespace Upgrade {

enum class SizeFilters : uint32_t
{
   // No bit: every size
   All = 0,
   SwapchainResolution = 1 << 0,
   // The render resolution (TAA, SR)
   RenderResolution = 1 << 1,
   // The output's aspect ratio, within the pixel threshold: also catches render resolution targets and bloom-like downscales
   SwapchainAspectRatio = 1 << 2,
   RenderAspectRatio = 1 << 3,
   // Rules::custom_aspect_ratios: games that render 16:9 internally on any window
   CustomAspectRatio = 1 << 4,
   // Rules::custom_sizes
   CustomSize = 1 << 5,
   // Power of two mips of the larger of render and output resolution
   Mips = 1 << 6,
   Cubes = 1 << 7,
   SwapchainResolutionWidth = 1 << 8,
   SwapchainResolutionHeight = 1 << 9,
   DisplayResolution = 1 << 10,
   DisplayAspectRatio = 1 << 11,
   // Resolutions padded to multiples of 4 pixels per axis (Unreal) for textures that are
   PadTo4Px = 1 << 12,
   No1Px = 1 << 13,
};

constexpr SizeFilters operator|(SizeFilters a, SizeFilters b)
{
   return SizeFilters(uint32_t(a) | uint32_t(b));
}

constexpr bool Has(SizeFilters filters, SizeFilters filter)
{
   return (uint32_t(filters) & uint32_t(filter)) != 0;
}

enum class LutDimensions : uint8_t
{
   _1D,
   _2D,
   _3D,
   _2DAnd3D,
};

struct Lut
{
   // 1D: the width; 2D: the height (width is size squared); 3D: every side. UINT32_MAX: no LUT.
   uint32_t size = UINT32_MAX;
   LutDimensions dimensions = LutDimensions::_2D;
};

// A texture matching `filter` (width, height, depth or layers, samples; 0 ignores one) and
// `format` (UNKNOWN: any) gets `size` (0 keeps one)
struct CustomDimensions
{
   Math::uint4 filter = {};
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   Math::uint4 size = {};
};

enum class Method : uint8_t
{
   // A mirror in the upgraded desc, swapped in at binds; the game's texture is kept as it asked
   Mirror,
   // The game's texture itself is created upgraded, its views, copies and uploads converted. Textures that can't be (shared ones, other
   // samples or layers, a placed one its heap can't hold) get a mirror. Changing it needs a restart.
   InPlace,
};

struct TextureInfo;

struct Rules
{
   Method method = Method::Mirror;
   // InPlace: the texture's GetDesc returns the game's desc to the game. Off, textures the game makes from the desc it read are
   // upgraded with it.
   bool spoof_description = true;
   // Render targets and UAVs of these formats get RGBA16F mirrors
   std::vector<DXGI_FORMAT> formats;
   // Depth textures of these get 32 bit depth (keeping a stencil)
   std::vector<DXGI_FORMAT> depth_formats;
   // For 2D textures (LUTs and cubes apart)
   SizeFilters size_filters = SizeFilters::SwapchainResolution | SizeFilters::SwapchainAspectRatio;
   std::vector<float> custom_aspect_ratios = {16.f / 9.f};
   std::vector<Math::uint2> custom_sizes;
   uint32_t aspect_ratio_pixel_threshold = 1;
   Lut lut;
   // A size change, a scaled mirror
   std::vector<CustomDimensions> custom_dimensions;
   // Veto a direct upgrade at creation. May run concurrently for in-place and mirror candidates.
   bool (*filter_upgrade_resource)(const TextureInfo& original, bool has_initial_data) = nullptr;
};

// The game's textures Luma upgrades, once, in Init
void SetRules(const Rules& rules);
} // namespace Upgrade
} // namespace Resources
} // namespace Luma

namespace Luma {
namespace Resources {
namespace Scaling {

enum class Mode : uint8_t
{
   None,
   // Creates scaled mirrors (output/custom size) and proportionally rescales viewports, scissors, copy boxes and clear rects
   ResourcesAndViewports,
   // Render targets are already output-sized (UE DRS sub-rect); expands viewports and scissors to target_resolution while active
   ViewportsOnly,
};

struct Options
{
   Mode mode = Mode::None;
   // Optional declarative activation window by shader hash; games may also call Begin/End from draw callbacks
   std::vector<uint32_t> activate_after_hashes;
   std::vector<uint32_t> deactivate_at_hashes;
   bool scale_viewports = true;
   bool scale_scissors = true;
};

// Per-device activation window (thread-affine: scoped to the thread that called Begin)
void Begin(Device device);
void End(Device device);
bool IsActive(Device device);
void SetTargetResolution(Device device, Math::uint2 size);
// The viewport the game last bound at `index` on the list, before scaling. None while the viewports aren't tracked (Mode::None).
std::optional<D3D12_VIEWPORT> GetViewport(ID3D12GraphicsCommandList* command_list, UINT index = 0);
} // namespace Scaling
} // namespace Resources
} // namespace Luma

namespace Luma {
namespace Resources {
namespace Chains {

enum class Mode : uint8_t
{
   None,
   // Copies and resolves from a mirrored source propagate to the destination
   Direct,
   // Draws and dispatches reading a mirrored SRV or UAV also propagate to their bound RTVs and UAVs
   DirectAndIndirect,
};

// A shader pass that seeds mirror creation on specific output slots
struct Seed
{
   std::vector<uint8_t> rtv_slots;
   std::vector<uint8_t> uav_slots;
   // When scaling is active this frame, the mirror created by this seed scales to output resolution
   bool scale = false;
   // Optional chain mode override for the rest of the frame when this seed runs (highest priority wins; reset on Present)
   Mode mode = Mode::None;
   // Optional runtime profile check, evaluated only after a shader hash match.
   bool (*enabled)() = nullptr;
};

struct Options
{
   Mode mode = Mode::None;
   // Opt-in when seeds are registered at runtime via AddSeed() after Init()
   bool dynamic_seeds = false;
   std::unordered_map<uint32_t, Seed> seeds;
};
} // namespace Chains
} // namespace Resources
} // namespace Luma

namespace Luma {
namespace Resources {
namespace Bindings {

struct Options
{
   uint32_t d3d12_space = 100; // 0 falls back to space 0 at D3D11's slots
   bool static_samplers = false; // Opt-in: alters every extended root signature
   bool track_cbuffers = false; // D3D12: track upload-heap cbuffers and descriptors for Resources::Database::ReadBoundCBuffer
   bool track_compute = false; // D3D12: replay root arguments after Draw compute passes
};
} // namespace Bindings
} // namespace Resources
} // namespace Luma

namespace Luma {
namespace Resources {
namespace Samplers {

struct Options
{
   bool upgrade = false;
   bool upgrade_comparison = true;
   bool force_upgrade_linear = false;
};

void SetLodBias(Device device, std::optional<float> offset);
} // namespace Samplers
} // namespace Resources
} // namespace Luma

namespace Luma {
namespace Resources {
namespace Textures {

// Game::Options::textures: fixed for the process
struct Options
{
   // All of them or none: a game that uses none loads nothing
   bool load = false;
};
} // namespace Textures
} // namespace Resources
} // namespace Luma

// The HLSL types the cbuffer structs below are written with, for their C++ side: Core's job, so the game's file holds only its structs
namespace CB {

using namespace Luma::Math;
using uint = uint32_t;
} // namespace CB

// The structs of the cbuffers, shared with the shaders: the game's parts from its Shaders folder, when it has
// them (CBuffers.hlsl defines empty ones otherwise, as in HLSL), then Luma's with the game's parts in them
#if __has_include("Includes/GameCBuffers.hlsl")
#include "Includes/GameCBuffers.hlsl"
#endif
#include "Includes/Core/CBuffers.hlsl"

// HLSL starts a struct on a new 16 byte register, C++ after the member before it: what comes before a game's part is a multiple
// of 16 bytes on both sides (CBuffers.hlsl), and a game's part is made of 32 bit scalars and vectors (Includes/GameCBuffers.hlsl)
static_assert(std::is_standard_layout_v<CB::DisplayCompositionSettings> && std::is_trivially_copyable_v<CB::DisplayCompositionSettings>);
static_assert(sizeof(CB::DisplayCompositionSettings) % 16 == 0, "DisplayCompositionSettings must be a multiple of 16 bytes");
static_assert(std::is_standard_layout_v<CB::LumaGlobalSettings> && std::is_trivially_copyable_v<CB::LumaGlobalSettings>);
static_assert(std::is_standard_layout_v<CB::LumaInstanceData> && std::is_trivially_copyable_v<CB::LumaInstanceData>);
static_assert(offsetof(CB::LumaGlobalSettings, DisplayComposition) % 16 == 0, "LumaSettings' part before DisplayComposition must be a multiple of 16 bytes");
static_assert(offsetof(CB::LumaGlobalSettings, GameSettings) % 16 == 0, "LumaSettings' part before GameSettings must be a multiple of 16 bytes");
static_assert(offsetof(CB::LumaInstanceData, GameData) % 16 == 0, "LumaData's part before GameData must be a multiple of 16 bytes");
static_assert(alignof(CB::LumaGameSettings) == 4 && alignof(CB::LumaGameData) == 4, "A game's cbuffer part has 32 bit members only");

namespace Luma {

struct Resolutions;

namespace Game {

struct GameDeviceData;
}
} // namespace Luma

namespace Luma {
namespace Resources {
namespace LumaCBuffers {

// The game's part of LumaData is filled on any recording thread. Use the same resolution snapshot as Core.
// The context may have no game-owned device data.
using UpdateLumaInstanceData = void (*)(CB::LumaInstanceData& data, const Game::GameDeviceData* game_data, const Resolutions& resolutions);

// Game::Options::cbuffers: fixed for the process, they shape the cbuffers and are compiled into every shader
struct Options
{
   // Two different ones of 0 to 13
   uint32_t settings_slot = 13;
   uint32_t data_slot = 12;
   UpdateLumaInstanceData update_luma_instance_data = nullptr;
   // After a draw that bound Luma's cbuffers, the game's buffers at the two slots are bound
   // again, for games that bind theirs there once and expect them to stay. Hooks every *SetConstantBuffers.
   bool restore_after_draw = false;
};

// Core's part and the game's (GameSettings), which the settings registry's bindings write. Written on the presenting thread only (Init, the present and swapchain callbacks, the settings registry and the overlay).
// Uploads don't read it: they copy what MarkSettingsDirty published, at the end of every present and when the game calls it after a change within a frame.
// Its sizes and FrameIndex are written per upload, from the uploading context's device.
extern CB::LumaGlobalSettings cb_luma_global_settings;
// Presenting thread: publishes cb_luma_global_settings for the uploads, and every context uploads LumaSettings again at its next draw
// with a Luma shader. Core does at the end of every present: call it to show a change made elsewhere (on_init_swapchain) sooner.
void MarkSettingsDirty();
} // namespace LumaCBuffers
} // namespace Resources
} // namespace Luma
