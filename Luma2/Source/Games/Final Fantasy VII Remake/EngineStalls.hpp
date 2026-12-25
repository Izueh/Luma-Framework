#pragma once

// Engine stall mitigations for FF7R: skips contended end-of-frame upload page trims and moves OS page VirtualFree
// calls off the worker-contended allocator lock onto a background thread.
namespace FF7R {
namespace EngineStalls {

void Install();
void SetSkipContendedPageTrim(bool enabled);
} // namespace EngineStalls
} // namespace FF7R
