#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/Device.hpp"
#include "Common/Math.hpp"
#include "Common/ShaderStage.hpp"
#include "Resources/Resources.hpp"
#include "Shaders/ShaderTypes.hpp"
#include "Utils/Hash.hpp"

namespace Luma {

struct DeviceData;
}

namespace Luma {
namespace Resources {
namespace Database {

enum class Kind : uint8_t
{
   Shader,
   ConstantBuffer,
   Texture, // Loaded from disk (.dds), bound as a shader resource view
   RuntimeTexture, // Tagged from a game pass or lazily created/copied at runtime
};

constexpr bool IsTexture(Kind kind)
{
   return kind == Kind::Texture || kind == Kind::RuntimeTexture;
}

// Core's entries are read-only: a game registering one of their names is refused
enum class Owner : uint8_t
{
   Core,
   Game,
};

enum class RuntimeView : uint8_t
{
   Default,
   Stencil, // Plane 1 of a typeless depth-stencil texture (X32_TYPELESS_G8X24_UINT / X24_TYPELESS_G8_UINT)
};

// What a constant buffer's contents are written for: the device of the context uploading them and its state, which the context
// finds once (a write, at every draw with a Luma shader, looks nothing up)
struct WriteTarget
{
   Device device;
   const DeviceData* device_data = nullptr;
   Math::float2 position_scale = {1.f, 1.f}; // Per draw
};

struct Entry
{
   uint64_t name_hash = 0;
   std::string name;
   Kind kind = Kind::Shader;
   Owner owner = Owner::Core;
   // Shaders: their stage, compiled by Shaders and published here
   ShaderStage stage = ShaderStage::Pixel;
   std::string file; // Shaders: from the Shaders root. Textures: from the Textures root.
   // Constant buffers: their size and their contents now for a pass's custom values and the context's device. With a stamp, which moves whenever their contents may have changed, a context writes and uploads them only when it moved since its last upload (LumaSettings). Without, it writes them at every bind and uploads when the bytes differ from its last upload (LumaData).
   uint32_t size = 0;
   void (*write)(std::span<std::byte> destination, const CustomData& custom, const WriteTarget& target) = nullptr;
   uint64_t (*get_stamp)() = nullptr;
   // RuntimeTexture: when Core retires its managed GPU texture
   Invalidation invalidation = Invalidation::None;
   RuntimeView runtime_view = RuntimeView::Default;
   // RuntimeTexture: whether one of Core's readers of the entry runs now (SetReader). A Tag::Copy is made only then; always for an
   // entry without (a game's own, which its shaders read).
   bool (*is_read)() = nullptr;
};

struct Upload
{
   uint64_t stamp = 0;
   std::vector<std::byte> bytes;
   bool done = false;
};

bool NeedsUpload(const Upload& upload, uint64_t stamp);
bool ReplaceIfChanged(Upload& upload, std::vector<std::byte>& written);

template <typename EmitFn>
void UploadIfDirty(const Entry& entry, Upload& upload, std::vector<std::byte>& scratch, const CustomData& custom, const WriteTarget& target, EmitFn&& emit)
{
   if (entry.get_stamp)
   {
      const uint64_t stamp = entry.get_stamp();
      if (!NeedsUpload(upload, stamp))
         return;
#if DEVELOPMENT
      scratch.resize(entry.size);
      upload.done = emit([&](std::span<std::byte> destination) {
         entry.write(scratch, custom, target);
         std::ranges::copy(scratch, destination.begin());
      });
      if (upload.done)
         upload.bytes.swap(scratch);
#else
      upload.done = emit([&](std::span<std::byte> destination) { entry.write(destination, custom, target); });
#endif
      upload.stamp = stamp;
      return;
   }
   scratch.resize(entry.size);
   entry.write(scratch, custom, target);
   if (ReplaceIfChanged(upload, scratch))
      upload.done = emit([&](std::span<std::byte> destination) { std::ranges::copy(upload.bytes, destination.begin()); });
}

void RegisterRuntimeDefaults();
// Init only except for new shader names registered by AddCustom. Core wins duplicate game names during init.
std::optional<uint32_t> Register(Entry entry);
std::optional<uint32_t> Find(uint64_t name_hash);
// Init only, after the entry's registration: what says Core reads the entry now
void SetReader(uint64_t name_hash, bool (*is_read)());
bool IsRead(const Entry& entry);
const Entry& Get(uint32_t index);
uint32_t GetCount();
std::string_view GetName(uint64_t name_hash);

struct ShaderState
{
   std::shared_ptr<const Shaders::CompiledShader> compiled; // A failed build keeps the last successful bytecode
   std::string messages;
   bool failed = false;
};

// A device's compiled Luma shaders (Shaders::Store), by entry. Never held with another lock.
struct ShaderStates
{
   mutable std::shared_mutex mutex;
   std::vector<ShaderState> by_entry = std::vector<ShaderState>(GetCount());
   std::atomic<uint64_t> generation = 0;
};

// Presenting thread: a build's shaders, by entry. Equal bytes keep the compiled shader they had, so no object is recreated.
void PublishShaders(Shaders::Store& store, std::vector<std::pair<uint32_t, ShaderState>> shaders);
// Any thread.
ShaderState GetShader(const Shaders::Store& store, uint32_t index);

struct ShaderPair
{
   std::shared_ptr<const Shaders::CompiledShader> vertex;
   std::shared_ptr<const Shaders::CompiledShader> pixel;
   uint64_t generation;
};

ShaderPair GetShaderPair(const Shaders::Store& store, uint32_t vertex, uint32_t pixel);
// Any thread: changes with every publication to the store
uint64_t GetGeneration(const Shaders::Store& store);

// Retires RuntimeTexture entries whose invalidation flags match reason.
void Invalidate(ID3D11Device* device, Invalidation reason);
void Invalidate(ID3D12Device* device, Invalidation reason);
void Invalidate(Device device, Invalidation reason);
} // namespace Database
} // namespace Resources
} // namespace Luma
