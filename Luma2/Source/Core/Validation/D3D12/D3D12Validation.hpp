#pragma once

#include <d3d12.h>

namespace Luma {
namespace Validation {
namespace D3D12 {

void EnableDebugLayer();
void WatchDeviceMessages(ID3D12Device* device);
// At every present
void ReadMessages();
void StopWatchingDevice(ID3D12Device* device);
bool IsDredOn();
// DRED: names the game's compute shader before its dispatch (`replaced`: Luma's variant runs), a breadcrumb context
void MarkDispatch(ID3D12GraphicsCommandList* command_list, uint32_t compute_hash, bool replaced);
// DRED: names each unnamed command list after the module that submits it (`caller`), so a hang names whose work it was
void NameSubmitted(UINT count, ID3D12CommandList* const* command_lists, const void* caller);
// The device was lost: its removal reason, and DRED's breadcrumbs and page fault when it's on. Once per process.
void ReportDeviceRemoved(ID3D12Device* device);
} // namespace D3D12
} // namespace Validation
} // namespace Luma
