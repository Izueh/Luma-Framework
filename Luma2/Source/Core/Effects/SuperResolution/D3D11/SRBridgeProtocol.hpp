#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

// Single outstanding request. The host publishes with the request event, the helper
// replies with the completion event. All handle values refer to the host process.
namespace Luma::Effects::SR::Bridge {
inline constexpr uint32_t VERSION = 2;
inline constexpr size_t TEXTURES = 7; // INPUT_BINDINGS order
inline constexpr size_t PROVIDERS = 4; // SR::Type order
enum class Command : uint32_t
{
   Initialize,
   Draw,
   Shutdown
};

#pragma pack(push, 8)

struct ProviderInfo
{
   uint32_t initialized, supported, automatic, minimum, models;
   char version[44];
};

struct Configuration
{
   uint32_t output_width, output_height, render_width, render_height;
   uint32_t dynamic, hdr, inverted, jittered;
   float scale_x, scale_y;
   uint32_t auto_exposure, preset, firefly, model;
};

struct Frame
{
   uint32_t width, height;
   float jitter_x, jitter_y, fov, near_plane, far_plane, exposure, delta;
   uint32_t reset;
   float sharpness, velocity;
   uint32_t debug, reserved;
};

struct alignas(8) Message
{
   uint32_t version;
   Command command;
   uint32_t luid_low;
   int32_t luid_high;
   uint32_t provider, success, phases, generation;
   uint64_t fence, textures[TEXTURES], frame_index, input_value;
   Configuration settings;
   Frame frame;
   ProviderInfo providers[PROVIDERS];
};

#pragma pack(pop)

static_assert(sizeof(ProviderInfo) == 64 && sizeof(Configuration) == 56 && sizeof(Frame) == 56);
static_assert(std::is_trivially_copyable_v<Message> && std::is_standard_layout_v<Message>);
static_assert(sizeof(Message) == 480 && alignof(Message) == 8);
static_assert(offsetof(Message, fence) == 32 && offsetof(Message, settings) == 112 && offsetof(Message, providers) == 224);
} // namespace Luma::Effects::SR::Bridge
