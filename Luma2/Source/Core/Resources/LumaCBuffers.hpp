#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "Common/Api.hpp"
#include "Common/Math.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Hooks/HookFunctions.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Resources/Resources.hpp"

namespace Luma {
namespace Game {

// Defined by a game that has per-device data (Luma.hpp)
struct GameDeviceData;
} // namespace Game

namespace Resources {
namespace Database {

struct CustomData;
struct WriteTarget;
} // namespace Database

namespace LumaCBuffers {

constexpr uint32_t SETTINGS_SIZE = (sizeof(CB::LumaGlobalSettings) + 15) / 16 * 16;
constexpr uint32_t DATA_SIZE = (sizeof(CB::LumaInstanceData) + 15) / 16 * 16;

struct DevSetting
{
   float default_value = 0.f;
   float min = 0.f;
   float max = 1.f;
   std::string name;
};

// Init only (Game::SetOptions)
void SetOptions(const Options& options);
const Options& GetOptions();
// After the game's Init and the roots: the two database entries, and the dev sliders (DevSetting01 to 10 of LumaSettings) as
// Development settings named from CBuffers.hlsl
void Register();
Hooks::D3D11::Functions GetD3D11Functions();

// Any thread: bumps LumaSettings' stamp without republishing cb_luma_global_settings (e.g. when a device's resolutions change)
void BumpSettingsStamp();
// Any thread: LumaSettings' stamp, which moves at every present, with a device's resolutions and when it's marked dirty. Read
// before the contents are copied, so an upload's contents are never older than the stamp it records.
uint64_t GetSettingsStamp();

std::vector<Shaders::Request> GetRequests();
std::vector<Shaders::Compiler::Define> GetDefines(Api api = Api::D3D11);
// LumaSettings 0, LumaData 1, other entries none: D3D12 binds them at Luma's root parameters, in this order
std::optional<uint32_t> GetRootIndex(uint32_t entry);

// Their contents now for the context's device: the published LumaSettings, LumaData with a pass's custom values and the game's
// part. Any thread.
void WriteSettings(std::span<std::byte> destination, const Database::CustomData& custom, const Database::WriteTarget& target);
void WriteData(std::span<std::byte> destination, const Database::CustomData& custom, const Database::WriteTarget& target);

// The "float DevSetting01; // Default, Min, Max, Name" lines of CBuffers.hlsl, each part optional
std::vector<DevSetting> ParseDevSettings(std::string_view text);
} // namespace LumaCBuffers
} // namespace Resources
} // namespace Luma
