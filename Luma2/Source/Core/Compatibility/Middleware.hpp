#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Luma {
namespace Compat {
namespace Middleware {
// Overrides applied to SR implementations that ship with the game (Direct NGX, Streamline DLSS, native FSR, native XeSS).
// Distinct from Luma's own Effects::SR (Game::Options::sr).
struct SrOptions
{
   std::optional<bool> force_hdr;
   std::optional<bool> force_auto_exposure;
   std::optional<float> force_pre_exposure;
   std::optional<uint32_t> force_render_preset; // DLSS render preset hint (ignored by non-DLSS backends)
};

// Compatibility options for Frame Generation implementations that ship with the game (Streamline DLSS-G, native FSR FG, native XeSS-FG).
// Distinct from Luma's own Effects::FG (Game::Options::fg).
struct FgOptions
{
   bool encode_hudless = true;
};

// Game::Options::middleware: support for SR and FG implementations that ship with the game.
struct Options
{
   SrOptions sr;
   FgOptions fg;
   // Substitute Luma mirrors for native resources passed to game-shipped SR and FG middleware while Luma is enabled
   bool mirror_resources = true;
};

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

// Init only (Game::SetOptions)
void SetOptions(const Options& options);
const Options& GetOptions();
// Registers Development/Test override settings before Game::Init
void Register();
// Scans already-loaded middleware DLLs and installs hooks via Hooks::Declare
void Start();
// Called from the DLL loader notification when any module loads (safe under the loader lock)
void OnModuleLoaded(std::wstring_view name, void* base);

// True once the game initializes its own native FG (Streamline DLSS-G, native FSR FG, or native XeSS-FG).
// Luma's own Effects::FG checks this so it never double-initializes Streamline or double-wraps a swapchain.
bool HasNativeFg();
void RecordNativeFgActive(std::string_view provider);

// Runtime effective values (combining Game::Options::middleware with Development/Test live settings)
bool ShouldMirrorResources();
std::optional<bool> GetForceHdr();
std::optional<bool> GetForceAutoExposure();
std::optional<float> GetForcePreExposure();
std::optional<uint32_t> GetForceRenderPreset();

// Telemetry counters for luma_status / UI
void MarkNgxHooked();
void MarkStreamlineHooked();
void MarkFfxHooked();
void MarkXeSSHooked();
void MarkXeSSFgHooked();
void RecordSrCall();
void RecordFgCall();
void RecordMirroredResource(uint64_t count = 1);
void RecordHdrOverride();
Status GetStatus();

// Pure flag-mutation helpers shared by the hooks and unit tests
int ApplyNgxDlssCreateFlags(int flags, const SrOptions& opts);
uint32_t ApplyFfxUpscaleCreateFlags(uint32_t flags, const SrOptions& opts);
uint32_t ApplyXeSSInitFlags(uint32_t flags, const SrOptions& opts);
} // namespace Middleware
} // namespace Compat
} // namespace Luma
