#pragma once

#include <cstdint>
#include <expected>

#include <d3d11.h>

#include "Common/ShaderStage.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/D3D11/D3D11Shaders.hpp"
#include "Shaders/Shaders.hpp"

// Resources::Database's objects on each D3D11 device, owned by the device's state and released when the game releases the
// device. Binding them is the "fulfil" step: a compiled shader's requests are bound where it runs.
namespace Luma {
namespace Resources {
namespace Database {
// Device lifecycle
// An object for every entry: buffers, and the shaders published so far
void CreateDeviceObjects(ID3D11Device* device);
// The game released the device: every object is released
void ReleaseDeviceObjects(ID3D11Device* device);

// Runtime textures: zero-copy per-frame tags and persistent managed textures
void TagResource(ID3D11Device* device, uint64_t name_hash, ID3D11Resource* resource);
ID3D11Resource* TagBoundSRV(ID3D11DeviceContext* context, ShaderStage stage, UINT slot, uint64_t name_hash);
ID3D11Resource* TagBoundRTV(ID3D11DeviceContext* context, UINT slot, uint64_t name_hash);
ID3D11Resource* TagBoundDSV(ID3D11DeviceContext* context, uint64_t name_hash);
ID3D11Texture2D* EnsureTexture(ID3D11Device* device, uint64_t name_hash, UINT width, UINT height, DXGI_FORMAT format, UINT bind_flags);
ID3D11Resource* GetResource(ID3D11Device* device, uint64_t name_hash);
ID3D11ShaderResourceView* GetSRV(ID3D11Device* device, uint64_t name_hash);
ID3D11RenderTargetView* GetRTV(ID3D11Device* device, uint64_t name_hash);
ID3D11UnorderedAccessView* GetUAV(ID3D11Device* device, uint64_t name_hash);
void ClearFrameTags(ID3D11Device* device);

namespace D3D11 {
// Presenting thread, at the device's present: objects for the shaders published since, replaced ones released when unused
void UpdateShaderObjects(ID3D11Device* device);

// Static shader and texture lookups
// Any thread: a shader entry's object and compiled shader, null until it compiled. Valid until the second present after a reload
// replaces it: for a pass, not to keep.
const Shaders::D3D11::Live* GetShader(ID3D11Device* device, uint64_t name_hash);
// Any thread: a texture entry's view on the device, null if it couldn't be loaded (or there's no such entry). Lives as long as the device.
ID3D11ShaderResourceView* GetTexture(ID3D11Device* device, uint64_t name_hash);

// Runtime texture tags and copies
ID3D11Resource* TagBoundUAV(ID3D11DeviceContext* context, UINT slot, uint64_t name_hash);
ID3D11Texture2D* CopyBoundSRV(ID3D11DeviceContext* context, ShaderStage stage, UINT slot, uint64_t name_hash, DXGI_FORMAT format_override = DXGI_FORMAT_UNKNOWN,
   UINT extra_bind_flags = 0);
ID3D11Texture2D* CopyBoundRTV(ID3D11DeviceContext* context, UINT slot, uint64_t name_hash, DXGI_FORMAT format_override = DXGI_FORMAT_UNKNOWN, UINT extra_bind_flags = 0);

// Luma bindings and upload tracking
enum class BindError : uint8_t
{
   MissingResource,
};
// A missing request fails before any uploads or binds. A successful result says whether anything was bound.
std::expected<bool, BindError> BindPatchRequests(ID3D11DeviceContext* context, ShaderStage stage, const Shaders::CompiledShader& compiled);
// The requests of `compiled`, a shader running on `stage` of the context: each entry uploaded where its contents changed for this context
// (LumaData with `custom`), and bound at the register it declared. Nothing while Luma is off, unless `while_off` (display composition,
// which writes the real buffer either way). Whether anything was bound.
bool BindRequested(ID3D11DeviceContext* context, ShaderStage stage, const Shaders::CompiledShader& compiled, const CustomData& custom, bool while_off = false);
#if DEVELOPMENT
std::span<const std::byte> GetBoundCbuffer(ID3D11DeviceContext* context, ShaderStage stage, uint32_t slot, uint32_t entry);
#endif
// What the context's buffers hold is unknown after a command list boundary (a deferred context's next list starts empty, an
// executed list may have uploaded its own): they're uploaded again
void ForgetUploads(ID3D11DeviceContext* context);
} // namespace D3D11
} // namespace Database
} // namespace Resources
} // namespace Luma
