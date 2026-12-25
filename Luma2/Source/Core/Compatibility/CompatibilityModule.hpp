#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "Compatibility/Compatibility.hpp"

namespace Luma {
namespace Compatibility {

// The game-shipped SR and FG libraries, for luma_status and the overlay
struct Status
{
   bool ngx_hooked = false;
   bool streamline_hooked = false;
   bool ffx_hooked = false;
   bool xess_hooked = false;
   bool xess_fg_hooked = false;
   bool native_fg_active = false;
   std::string native_fg_provider;
   uint64_t sr_calls = 0;
   uint64_t fg_calls = 0;
   uint64_t mirrored_resources = 0;
   uint64_t hdr_overrides = 0;
};

// Init only (Game::SetOptions).
void SetOptions(const Options& options);
// Before Game::Init, so the Development/Test overrides exist when defaults are set.
void Register();
// Hooks the libraries already loaded (Hooks::Declare); later ones are hooked from the loader notification
void Start();
// Any module loaded (under the loader lock)
void OnModuleLoaded(std::wstring_view name, void* base);

// The game started its own FG (Streamline DLSS-G, native FSR FG or native XeSS-FG): Effects::FG stands down, so it never initializes
// Streamline twice or wraps a swapchain twice
bool HasNativeFg();

Status GetStatus();
} // namespace Compatibility
} // namespace Luma
