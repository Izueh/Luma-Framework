#pragma once

#include <d3d11.h>

namespace Luma::Resources::Utilities::D3D11 {
bool Copy(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target);
// Compute inputs need SRV binding and outputs UAV binding. In-place operations need typed UAV loads.
// Single-sample, non-array textures. Mips reads and writes UAVs, starting from level zero.
bool SanitizeRGBA(ID3D11DeviceContext* context, ID3D11Texture2D* texture);
bool SanitizeAlpha(ID3D11DeviceContext* context, ID3D11Texture2D* texture);
bool GenerateSanitizedMips(ID3D11DeviceContext* context, ID3D11Texture2D* texture);
bool KarisAverage(ID3D11DeviceContext* context, ID3D11Texture2D* source, ID3D11Texture2D* target);
bool NormalizeLUT3D(ID3D11DeviceContext* context, ID3D11Texture3D* source, ID3D11Texture3D* target);
} // namespace Luma::Resources::Utilities::D3D11
