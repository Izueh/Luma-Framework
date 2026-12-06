#pragma once

#include <d3d11_4.h>

namespace Luma {
namespace Resources {
namespace Pool {
namespace D3D11 {
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(IUnknown*);

void SetOriginalFunctions(ReleaseFn buffer_release, ReleaseFn texture2d_release);

// Returns true when an idle pooled resource satisfies the request and populates out_buffer/out_texture with +1 ref.
bool TryAcquireBuffer(ID3D11Device* device, const D3D11_BUFFER_DESC& desc, ID3D11Buffer** out_buffer);
void RegisterBuffer(ID3D11Device* device, ID3D11Buffer* buffer, const D3D11_BUFFER_DESC& desc);

bool TryAcquireTexture2D(ID3D11Device* device, const D3D11_TEXTURE2D_DESC1& desc, ID3D11Texture2D** out_texture);
void RegisterTexture2D(ID3D11Device* device, ID3D11Texture2D* texture, const D3D11_TEXTURE2D_DESC1& desc);

// Intercepts ID3D11Buffer::Release / ID3D11Texture2D::Release on tracked resources. Returns true if handled.
bool OnRelease(IUnknown* resource, ReleaseFn orig_release, ULONG& out_remaining);

void OnPresent(ID3D11Device* device);
void FlushDevice(ID3D11Device* device);
void ReleaseDeviceObjects(ID3D11Device* device);
} // namespace D3D11
} // namespace Pool
} // namespace Resources
} // namespace Luma
