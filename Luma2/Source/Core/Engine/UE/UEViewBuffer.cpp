#include "Engine/UE/ViewBuffer.hpp"

#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "System/MemoryScan.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include <wrl/client.h>

namespace Luma {
namespace Engine {
namespace UE {
namespace ViewBuffer {
namespace {

// Constants
constexpr uint32_t MIN_VIEW_STRUCT_SIZE = 256;
constexpr uint32_t MAX_VIEW_STRUCT_SIZE = 32768;
constexpr int32_t MIN_VIEW_MEMBER_COUNT = 25;
constexpr int32_t MAX_VIEW_MEMBER_COUNT = 1024;
constexpr double UE_CM_TO_METERS = 0.01;
constexpr double UE_LWC_TILE_SIZE_CM = 2097152.0;
constexpr double CAMERA_CUT_DIST_CM_SQ = 500.0 * 500.0;
constexpr float CAMERA_CUT_COS_ANGLE = 0.70710678f; // 45 degrees

constexpr std::array<size_t, 7> CANDIDATE_MEMBER_STRIDES = {0x28, 0x30, 0x20, 0x38, 0x40, 0x48, 0x50};
constexpr std::array<size_t, 5> CANDIDATE_OFFSET_POS = {0x14, 0x10, 0x18, 0x1C, 0x20};

// Types
using Math::float2;
using Math::float3;
using Math::float4;
using Microsoft::WRL::ComPtr;

struct Section
{
   const uint8_t* begin = nullptr;
   size_t size = 0;
   bool executable = false;
};

// Offsets in bytes, negative if the engine's View doesn't have the member
struct ReflectedOffsets
{
   uint32_t size = 0; // Of the struct: its constants, then its resources
   uint32_t used_size = 0; // Up to the end of the last member below. A bound View has at least these.
   int32_t view_to_clip = -1;
   int32_t view_to_clip_no_aa = -1;
   int32_t clip_to_prev_clip = -1;
   int32_t translated_world_to_view = -1;
   int32_t temporal_aa_jitter = -1;
   int32_t view_size_and_inv_size = -1;
   int32_t buffer_size_and_inv_size = -1;
   int32_t view_rect_min = -1;
   int32_t world_camera_origin = -1;
   int32_t relative_world_camera_origin = -1;
   int32_t tile_offset = -1;
   int32_t view_right = -1;
   int32_t view_up = -1;
   int32_t view_forward = -1;
   int32_t pre_exposure = -1;
   int32_t one_over_pre_exposure = -1;
   int32_t material_texture_mip_bias = -1;
   int32_t camera_cut = -1;
};

struct ReflectedMember
{
   std::wstring_view name;
   int32_t ReflectedOffsets::* offset;
   uint32_t size;
};

struct DiscoveredMetadata
{
   bool is_shader_parameters_metadata = false;
   ReflectedOffsets offsets;
   uint32_t member_count = 0;
};

// In a D3D11 buffer's private data: what the game last wrote to it. Empty if that isn't a View.
struct ViewContents
{
   std::vector<std::byte> bytes;
};

struct MappedBuffer
{
   ID3D11Resource* resource = nullptr;
   const std::byte* contents = nullptr;
};

constexpr std::array REFLECTED_MEMBERS = {
   ReflectedMember{L"ViewToClip", &ReflectedOffsets::view_to_clip, 64},
   ReflectedMember{L"ViewToClipNoAA", &ReflectedOffsets::view_to_clip_no_aa, 64},
   ReflectedMember{L"ClipToPrevClip", &ReflectedOffsets::clip_to_prev_clip, 64},
   ReflectedMember{L"TranslatedWorldToView", &ReflectedOffsets::translated_world_to_view, 64},
   ReflectedMember{L"TemporalAAJitter", &ReflectedOffsets::temporal_aa_jitter, 16},
   ReflectedMember{L"ViewSizeAndInvSize", &ReflectedOffsets::view_size_and_inv_size, 16},
   ReflectedMember{L"BufferSizeAndInvSize", &ReflectedOffsets::buffer_size_and_inv_size, 16},
   ReflectedMember{L"ViewRectMin", &ReflectedOffsets::view_rect_min, 16},
   ReflectedMember{L"WorldCameraOrigin", &ReflectedOffsets::world_camera_origin, 12},
   ReflectedMember{L"RelativeWorldCameraOrigin", &ReflectedOffsets::relative_world_camera_origin, 12},
   ReflectedMember{L"RelativeWorldCameraOriginTO", &ReflectedOffsets::relative_world_camera_origin, 12},
   ReflectedMember{L"ViewTilePosition", &ReflectedOffsets::tile_offset, 12},
   ReflectedMember{L"TileOffset", &ReflectedOffsets::tile_offset, 12},
   ReflectedMember{L"ViewRight", &ReflectedOffsets::view_right, 12},
   ReflectedMember{L"ViewUp", &ReflectedOffsets::view_up, 12},
   ReflectedMember{L"ViewForward", &ReflectedOffsets::view_forward, 12},
   ReflectedMember{L"PreExposure", &ReflectedOffsets::pre_exposure, 4},
   ReflectedMember{L"OneOverPreExposure", &ReflectedOffsets::one_over_pre_exposure, 4},
   ReflectedMember{L"MaterialTextureMipBias", &ReflectedOffsets::material_texture_mip_bias, 4},
   ReflectedMember{L"CameraCut", &ReflectedOffsets::camera_cut, 4},
};

// State
std::mutex g_install_mutex;
bool g_install_attempted = false;
std::string_view g_install_error;
ReflectedOffsets g_offsets; // Constant once `g_active`, as `g_members`
uint32_t g_members = 0;
std::atomic<bool> g_active = false;
std::atomic<bool> g_resolved = false;
std::atomic<bool> g_logged_missing = false;
std::atomic<uint32_t> g_width = 0;
std::atomic<uint32_t> g_height = 0;
std::atomic<bool> g_has_fg_matrices = false;
thread_local MappedBuffer mapped_buffer; // UE writes a uniform buffer with a Map and Unmap in a row

// Helpers
// Pure C-style SEH helpers (no C++ objects with destructors in the same frame).
bool SafeReadWideString(const wchar_t* str, wchar_t* out, size_t max_chars)
{
   if (!str || !out || max_chars < 2)
      return false;
   __try
   {
      for (size_t i = 0; i < max_chars - 1; ++i)
      {
         const wchar_t ch = str[i];
         out[i] = ch;
         if (ch == L'\0')
            return i > 0;
      }
      out[max_chars - 1] = L'\0';
      return false;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return false;
   }
}

bool IsIdentifierChar(wchar_t ch, bool first)
{
   if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') || ch == L'_')
      return true;
   return !first && (ch >= L'0' && ch <= L'9');
}

bool IsValidIdentifier(const wchar_t* str, size_t max_len = 96)
{
   wchar_t buf[96];
   if (!SafeReadWideString(str, buf, std::min(max_len, std::size(buf))))
      return false;
   if (!IsIdentifierChar(buf[0], true))
      return false;
   for (size_t i = 1; buf[i] != L'\0'; ++i)
   {
      if (!IsIdentifierChar(buf[i], false))
         return false;
   }
   return true;
}

bool EqualsWide(const wchar_t* ptr, std::wstring_view expected)
{
   if (!ptr)
      return false;
   wchar_t buf[128];
   if (expected.size() + 1 > std::size(buf))
      return false;
   if (!SafeReadWideString(ptr, buf, std::size(buf)))
      return false;
   return std::wstring_view(buf) == expected;
}

bool IsSize(const float4& v)
{
   return v.x > 32.f && v.y > 32.f && v.x <= 16384.f && v.y <= 16384.f &&
      std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w) &&
      v.x == std::floor(v.x) && v.y == std::floor(v.y) &&
      std::abs(v.x * v.z - 1.f) < 1e-3f && std::abs(v.y * v.w - 1.f) < 1e-3f;
}

bool IsPerspectiveMatrix(const std::array<float4, 4>& m, float& out_fov, float& out_near, float& out_far)
{
   const auto& a = m[0];
   const auto& b = m[1];
   const auto& c = m[2];
   const auto& d = m[3];
   if (!(std::isfinite(a.x) && std::isfinite(b.y) && std::isfinite(c.z) && std::isfinite(c.w) && std::isfinite(d.z) && std::isfinite(d.w)))
      return false;
   if (!(a.x > 0.05f && a.x < 50.f && b.y > 0.05f && b.y < 50.f))
      return false;
   const float off_diag = std::abs(a.y) + std::abs(a.z) + std::abs(a.w) + std::abs(b.x) + std::abs(b.z) + std::abs(b.w) + std::abs(d.x) + std::abs(d.y) + std::abs(d.w);
   if (off_diag >= 0.005f || std::abs(c.w) < 0.95f || std::abs(c.w) > 1.05f)
      return false;
   const float denom = c.z - c.w;
   if (std::abs(denom) < 1e-6f)
      return false;
   const float near_m = (d.w - d.z) / denom * float(UE_CM_TO_METERS);
   const float far_m = c.z != 0.f ? (-d.z / c.z * float(UE_CM_TO_METERS)) : 100000.f;
   if (!(std::isfinite(near_m) && near_m > 0.f && near_m < 1000.f && std::isfinite(far_m) && far_m > near_m))
      return false;
   out_fov = 2.f * std::atan(1.f / b.y);
   out_near = near_m;
   out_far = far_m;
   return std::isfinite(out_fov) && out_fov > 0.05f && out_fov < 3.0f;
}

bool IsUnitVector3(const float3& v)
{
   if (!(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z)))
      return false;
   const float len_sq = v.x * v.x + v.y * v.y + v.z * v.z;
   return std::abs(len_sq - 1.f) < 0.05f;
}

bool InvertMatrix4x4(const std::array<float4, 4>& src, float (&dst)[16])
{
   double inv[16]{};
   double m[16]{};
   for (int r = 0; r < 4; ++r)
   {
      m[r * 4 + 0] = src[r].x;
      m[r * 4 + 1] = src[r].y;
      m[r * 4 + 2] = src[r].z;
      m[r * 4 + 3] = src[r].w;
   }

   inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
   inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
   inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
   inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
   inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
   inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
   inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
   inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
   inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
   inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
   inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
   inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
   inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
   inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
   inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
   inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

   const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
   if (!std::isfinite(det) || std::abs(det) < 1e-12)
      return false;
   const double inv_det = 1.0 / det;
   for (int i = 0; i < 16; ++i)
   {
      const double v = inv[i] * inv_det;
      if (!std::isfinite(v))
         return false;
      dst[i] = float(v);
   }
   return true;
}

std::vector<Section> GetSections(HMODULE module)
{
   std::vector<Section> sections;
   const auto* const base = reinterpret_cast<const uint8_t*>(module);
   if (!System::Memory::IsReadable(base, sizeof(IMAGE_DOS_HEADER)))
      return sections;
   const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
   if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 1024 * 1024)
      return sections;
   const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
   if (!System::Memory::IsReadable(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE)
      return sections;
   const size_t image_size = nt->OptionalHeader.SizeOfImage;
   const std::span table(IMAGE_FIRST_SECTION(nt), nt->FileHeader.NumberOfSections);
   if (!System::Memory::IsReadable(table.data(), table.size_bytes()))
      return sections;
   for (const auto& header : table)
   {
      if (header.VirtualAddress >= image_size)
         continue;
      const size_t size = std::min<size_t>(header.Misc.VirtualSize, image_size - header.VirtualAddress);
      const uint8_t* const begin = base + header.VirtualAddress;
      if (size && System::Memory::IsReadable(begin, size))
         sections.push_back({.begin = begin, .size = size, .executable = (header.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0});
   }
   return sections;
}

bool IsInData(const std::vector<Section>& sections, const void* address, size_t size)
{
   const uintptr_t pointer = reinterpret_cast<uintptr_t>(address);
   return std::ranges::any_of(sections, [&](const Section& section) {
      const uintptr_t begin = reinterpret_cast<uintptr_t>(section.begin);
      return !section.executable && pointer >= begin && pointer - begin <= section.size && size <= section.size - (pointer - begin);
   });
}

void RecordReflectedMember(std::wstring_view name, uint32_t offset, ReflectedOffsets& out)
{
   const auto member = std::ranges::find(REFLECTED_MEMBERS, name, &ReflectedMember::name);
   if (member == REFLECTED_MEMBERS.end() || offset + member->size > out.size)
      return;
   out.*member->offset = int32_t(offset);
   out.used_size = std::max(out.used_size, offset + member->size);
}

bool TryParseMemberArray(const std::vector<Section>& sections, const uint8_t* data, int32_t count, uint32_t struct_size,
   ReflectedOffsets& out_offsets, bool& out_has_line_number)
{
   if (count < MIN_VIEW_MEMBER_COUNT || count > MAX_VIEW_MEMBER_COUNT)
      return false;
   if (!System::Memory::IsReadable(data, size_t(count) * 0x20))
      return false;

   for (const size_t stride : CANDIDATE_MEMBER_STRIDES)
   {
      if (!System::Memory::IsReadable(data, size_t(count) * stride))
         continue;
      for (const size_t off_pos : CANDIDATE_OFFSET_POS)
      {
         if (off_pos + 4 > stride)
            continue;
         // Validate the first 8 members for valid identifier names and monotonic offsets.
         bool valid = true;
         uint32_t prev_off = 0;
         for (int32_t i = 0; i < 8; ++i)
         {
            const uint8_t* elem = data + size_t(i) * stride;
            const wchar_t* name_ptr = nullptr;
            const wchar_t* type_ptr = nullptr;
            uint32_t member_off = 0;
            std::memcpy(&name_ptr, elem, sizeof(name_ptr));
            std::memcpy(&type_ptr, elem + 8, sizeof(type_ptr));
            std::memcpy(&member_off, elem + off_pos, sizeof(member_off));
            if (!IsValidIdentifier(name_ptr))
            {
               valid = false;
               break;
            }
            if (type_ptr && !IsInData(sections, type_ptr, sizeof(wchar_t)))
            {
               valid = false;
               break;
            }
            if (member_off >= struct_size || (member_off % 4) != 0 || (i > 0 && member_off < prev_off))
            {
               valid = false;
               break;
            }
            prev_off = member_off;
         }
         if (!valid)
            continue;

         // Parse all members and verify signature fields exist.
         ReflectedOffsets candidate;
         candidate.size = struct_size;
         bool monotonic_ok = true;
         uint32_t last_off = 0;
         for (int32_t i = 0; i < count; ++i)
         {
            const uint8_t* elem = data + size_t(i) * stride;
            const wchar_t* name_ptr = nullptr;
            uint32_t member_off = 0;
            std::memcpy(&name_ptr, elem, sizeof(name_ptr));
            std::memcpy(&member_off, elem + off_pos, sizeof(member_off));
            if (member_off >= struct_size || (i > 0 && member_off < last_off))
            {
               monotonic_ok = false;
               break;
            }
            last_off = member_off;
            wchar_t name_buf[96]{};
            if (!SafeReadWideString(name_ptr, name_buf, std::size(name_buf)))
               continue;
            RecordReflectedMember(name_buf, member_off, candidate);
         }
         if (!monotonic_ok)
            continue;

         const bool has_core_fields =
            candidate.view_to_clip >= 0 &&
            candidate.view_size_and_inv_size >= 0 &&
            (candidate.world_camera_origin >= 0 || candidate.relative_world_camera_origin >= 0);
         if (!has_core_fields)
            continue;

         out_offsets = candidate;
         out_has_line_number = (off_pos >= 0x14);
         return true;
      }
   }
   return false;
}

std::optional<DiscoveredMetadata> FindViewMetadata(const std::vector<Section>& sections)
{
   // 1. Locate wide string L"FViewUniformShaderParameters" in non-executable sections.
   constexpr std::wstring_view target_struct_name = L"FViewUniformShaderParameters";
   const std::span<const std::byte> needle(
      reinterpret_cast<const std::byte*>(target_struct_name.data()),
      (target_struct_name.size() + 1) * sizeof(wchar_t));

   std::vector<const void*> name_ptrs;
   for (const auto& s : sections)
   {
      if (s.executable)
         continue;
      const auto hits = System::Memory::ScanForPattern({reinterpret_cast<const std::byte*>(s.begin), s.size}, needle, false, 2);
      for (const std::byte* hit : hits)
         name_ptrs.push_back(hit);
   }
   if (name_ptrs.empty())
      return std::nullopt;

   // 2. Scan data sections for aligned pointers referencing L"FViewUniformShaderParameters".
   for (const auto& s : sections)
   {
      if (s.executable || s.size < 0x60)
         continue;
      const size_t limit = (s.size - 0x60) & ~size_t(7);
      for (size_t off = 0; off <= limit; off += 8)
      {
         const void* candidate_ptr = nullptr;
         std::memcpy(&candidate_ptr, s.begin + off, sizeof(candidate_ptr));
         if (std::ranges::find(name_ptrs, candidate_ptr) == name_ptrs.end())
            continue;

         const uint8_t* meta = s.begin + off;
         // Verify ShaderVariableName == L"View" nearby (+0x08..+0x18).
         bool has_var_name = false;
         for (size_t var_off : {size_t(0x08), size_t(0x10), size_t(0x18)})
         {
            const wchar_t* var_ptr = nullptr;
            std::memcpy(&var_ptr, meta + var_off, sizeof(var_ptr));
            if (IsInData(sections, var_ptr, 10) && EqualsWide(var_ptr, L"View"))
            {
               has_var_name = true;
               break;
            }
         }
         if (!has_var_name)
            continue;

         // Collect candidate struct sizes (16-byte aligned uint32 in [256, 32768]) within [+0x10..+0x68].
         std::vector<uint32_t> candidate_sizes;
         for (size_t sz_off = 0x10; sz_off <= 0x68 && off + sz_off + 4 <= s.size; sz_off += 4)
         {
            uint32_t val = 0;
            std::memcpy(&val, meta + sz_off, sizeof(val));
            if (val >= MIN_VIEW_STRUCT_SIZE && val <= MAX_VIEW_STRUCT_SIZE && (val % 16) == 0)
               candidate_sizes.push_back(val);
         }

         // Probe nearby TArray<FMember> { const FMember* Data; int32 Num; int32 Max; } within [+0x18..+0xE0].
         for (size_t arr_off = 0x18; arr_off <= 0xE0 && off + arr_off + 16 <= s.size; arr_off += 8)
         {
            const uint8_t* members_data = nullptr;
            int32_t member_num = 0;
            int32_t member_max = 0;
            std::memcpy(&members_data, meta + arr_off, sizeof(members_data));
            std::memcpy(&member_num, meta + arr_off + 8, sizeof(member_num));
            std::memcpy(&member_max, meta + arr_off + 12, sizeof(member_max));
            if (!members_data || member_num < MIN_VIEW_MEMBER_COUNT || member_num > MAX_VIEW_MEMBER_COUNT)
               continue;
            if (member_max < member_num || member_max > 2048)
               continue;
            if (!System::Memory::IsReadable(members_data, 0x20))
               continue;

            for (const uint32_t sz : candidate_sizes)
            {
               ReflectedOffsets parsed;
               bool is_shader_params_meta = false;
               if (TryParseMemberArray(sections, members_data, member_num, sz, parsed, is_shader_params_meta))
               {
                  return DiscoveredMetadata{
                     .is_shader_parameters_metadata = is_shader_params_meta,
                     .offsets = parsed,
                     .member_count = uint32_t(member_num),
                  };
               }
            }
         }
      }
   }

   return std::nullopt;
}

bool ReadFloatAt(const uint8_t* buf, uint32_t size, int32_t offset, float& out)
{
   if (offset < 0 || uint32_t(offset) + sizeof(float) > size)
      return false;
   std::memcpy(&out, buf + offset, sizeof(float));
   return std::isfinite(out);
}

bool ReadVec2At(const uint8_t* buf, uint32_t size, int32_t offset, float2& out)
{
   if (offset < 0 || uint32_t(offset) + sizeof(float2) > size)
      return false;
   std::memcpy(&out, buf + offset, sizeof(float2));
   return std::isfinite(out.x) && std::isfinite(out.y);
}

bool ReadVec3At(const uint8_t* buf, uint32_t size, int32_t offset, float3& out)
{
   if (offset < 0 || uint32_t(offset) + sizeof(float3) > size)
      return false;
   std::memcpy(&out, buf + offset, sizeof(float3));
   return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
}

bool ReadVec4At(const uint8_t* buf, uint32_t size, int32_t offset, float4& out)
{
   if (offset < 0 || uint32_t(offset) + sizeof(float4) > size)
      return false;
   std::memcpy(&out, buf + offset, sizeof(float4));
   return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z) && std::isfinite(out.w);
}

bool ReadMat4At(const uint8_t* buf, uint32_t size, int32_t offset, std::array<float4, 4>& out)
{
   if (offset < 0 || uint32_t(offset) + 64 > size)
      return false;
   std::memcpy(out.data(), buf + offset, 64);
   for (const auto& r : out)
      if (!(std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.z) && std::isfinite(r.w)))
         return false;
   return true;
}

bool HasViewSize(const std::byte* contents)
{
   float4 size{};
   std::memcpy(&size, contents + g_offsets.view_size_and_inv_size, sizeof(size));
   return IsSize(size);
}

// `contents` has at least `used_size` bytes
std::optional<View> ExtractView(const std::byte* contents)
{
   const ReflectedOffsets& off = g_offsets;
   if (!HasViewSize(contents))
      return std::nullopt;
   alignas(16) uint8_t local[MAX_VIEW_STRUCT_SIZE];
   std::memcpy(local, contents, off.used_size);

   float4 view_size_inv{};
   ReadVec4At(local, off.used_size, off.view_size_and_inv_size, view_size_inv);

   std::array<float4, 4> view_to_clip{};
   float fov = 0.f, near_m = 0.f, far_m = 0.f;
   if (!ReadMat4At(local, off.used_size, off.view_to_clip, view_to_clip) || !IsPerspectiveMatrix(view_to_clip, fov, near_m, far_m))
      return std::nullopt;

   float4 buf_size_inv = view_size_inv;
   if (ReadVec4At(local, off.used_size, off.buffer_size_and_inv_size, buf_size_inv) && IsSize(buf_size_inv))
   {
      if (buf_size_inv.x + 4.f < view_size_inv.x || buf_size_inv.y + 4.f < view_size_inv.y)
         return std::nullopt;
   }
   else
   {
      buf_size_inv = view_size_inv;
   }

   // Optional orientation sanity check to filter shadow/orthographic/invalid buffers.
   float3 right{1.f, 0.f, 0.f}, up{0.f, 1.f, 0.f}, fwd{0.f, 0.f, 1.f};
   if (off.view_right >= 0 && ReadVec3At(local, off.used_size, off.view_right, right) && !IsUnitVector3(right))
      return std::nullopt;
   if (off.view_up >= 0 && ReadVec3At(local, off.used_size, off.view_up, up) && !IsUnitVector3(up))
      return std::nullopt;
   if (off.view_forward >= 0 && ReadVec3At(local, off.used_size, off.view_forward, fwd) && !IsUnitVector3(fwd))
      return std::nullopt;

   View view;
   view.size = {uint32_t(view_size_inv.x), uint32_t(view_size_inv.y)};
   view.buffer_size = {uint32_t(buf_size_inv.x), uint32_t(buf_size_inv.y)};
   view.buffer_size_and_inv_size = buf_size_inv;
   view.view_right = right;
   view.view_up = up;
   view.view_forward = fwd;

   ReadVec2At(local, off.used_size, off.view_rect_min, view.view_rect_min);

   // Camera origin (UE4 WorldCameraOrigin or UE5 LWC RelativeWorldCameraOrigin + TileOffset * 2097152).
   if (off.world_camera_origin >= 0)
   {
      ReadVec3At(local, off.used_size, off.world_camera_origin, view.world_camera_origin);
   }
   else if (off.relative_world_camera_origin >= 0)
   {
      float3 rel{};
      if (ReadVec3At(local, off.used_size, off.relative_world_camera_origin, rel))
      {
         float3 tile{};
         if (off.tile_offset >= 0 && ReadVec3At(local, off.used_size, off.tile_offset, tile))
         {
            view.world_camera_origin = {
               float(double(rel.x) + double(tile.x) * UE_LWC_TILE_SIZE_CM),
               float(double(rel.y) + double(tile.y) * UE_LWC_TILE_SIZE_CM),
               float(double(rel.z) + double(tile.z) * UE_LWC_TILE_SIZE_CM),
            };
         }
         else
         {
            view.world_camera_origin = rel;
         }
      }
   }

   // Un-jittered projection matrix & jitter extraction.
   std::array<float4, 4> proj_no_aa = view_to_clip;
   const bool has_no_aa = ReadMat4At(local, off.used_size, off.view_to_clip_no_aa, proj_no_aa);
   if (has_no_aa)
   {
      view.jitter = {view_to_clip[2].x - proj_no_aa[2].x, view_to_clip[2].y - proj_no_aa[2].y};
   }
   else
   {
      float4 taa_jitter{};
      if (ReadVec4At(local, off.used_size, off.temporal_aa_jitter, taa_jitter) &&
         std::abs(taa_jitter.x) <= view_size_inv.z * 1.1f && std::abs(taa_jitter.y) <= view_size_inv.w * 1.1f)
      {
         view.jitter = {taa_jitter.x, taa_jitter.y};
      }
      else
      {
         view.jitter = {view_to_clip[2].x, view_to_clip[2].y};
      }
      proj_no_aa[2].x = 0.f;
      proj_no_aa[2].y = 0.f;
   }
   view.view_to_clip_no_aa = proj_no_aa;

   // ClipToPrevClip.
   const bool has_clip_to_prev = ReadMat4At(local, off.used_size, off.clip_to_prev_clip, view.clip_to_prev);
   view.clip_index = off.clip_to_prev_clip >= 0 ? off.clip_to_prev_clip / 16 : -1;

   // TranslatedWorldToView (camera-centered view matrix for Frame Generation).
   const bool has_world_to_view = ReadMat4At(local, off.used_size, off.translated_world_to_view, view.world_to_view);

   // Exposure / mip bias.
   ReadFloatAt(local, off.used_size, off.pre_exposure, view.pre_exposure);
   if (!ReadFloatAt(local, off.used_size, off.one_over_pre_exposure, view.one_over_pre_exposure) || view.one_over_pre_exposure <= 0.f)
      view.one_over_pre_exposure = view.pre_exposure > 0.f ? (1.f / view.pre_exposure) : 1.f;
   ReadFloatAt(local, off.used_size, off.material_texture_mip_bias, view.material_texture_mip_bias);

   // Populate Luma Camera struct for SR and FG.
   auto& cam = view.camera;
   cam.jitter_pixels = {view.jitter.x * view_size_inv.x * 0.5f, -view.jitter.y * view_size_inv.y * 0.5f};
   cam.mvs_scale = {1.f, 1.f};
   cam.vert_fov = fov;
   cam.near_plane = near_m;
   cam.far_plane = far_m;
   cam.pre_exposure = view.pre_exposure;
   float camera_cut = 0.f;
   cam.camera_cut = ReadFloatAt(local, off.used_size, off.camera_cut, camera_cut) && camera_cut != 0.f;
   cam.has_matrices = has_world_to_view && has_clip_to_prev;
   if (cam.has_matrices)
   {
      std::memcpy(cam.world_to_view, view.world_to_view.data(), sizeof(cam.world_to_view));
      std::memcpy(cam.view_to_clip, view.view_to_clip_no_aa.data(), sizeof(cam.view_to_clip));
      std::memcpy(cam.clip_to_prev_clip, view.clip_to_prev.data(), sizeof(cam.clip_to_prev_clip));
      if (!InvertMatrix4x4(view.clip_to_prev, cam.prev_clip_to_clip))
      {
         std::memset(cam.prev_clip_to_clip, 0, sizeof(cam.prev_clip_to_clip));
         cam.prev_clip_to_clip[0] = cam.prev_clip_to_clip[5] = cam.prev_clip_to_clip[10] = cam.prev_clip_to_clip[15] = 1.f;
      }
   }

   return view;
}

// The game's pool rounds its buffers up to a power of two
bool CanHoldView(const D3D11_BUFFER_DESC& desc)
{
   return (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0 && desc.ByteWidth >= g_offsets.used_size && desc.ByteWidth <= std::bit_ceil(g_offsets.size);
}

void KeepContents(ID3D11Resource* buffer, const std::byte* contents)
{
   if (!HasViewSize(contents))
   {
      if (ViewContents* kept = Hooks::Lifetime::GetState<ViewContents>(buffer))
         kept->bytes.clear();
      return;
   }
   if (ViewContents* kept = Hooks::Lifetime::GetOrCreateState<ViewContents>(buffer, [] { return new ViewContents; }))
      kept->bytes.assign(contents, contents + g_offsets.used_size);
}

bool IsCameraCut(const View& view, const View& previous)
{
   const double dx = double(view.world_camera_origin.x) - double(previous.world_camera_origin.x);
   const double dy = double(view.world_camera_origin.y) - double(previous.world_camera_origin.y);
   const double dz = double(view.world_camera_origin.z) - double(previous.world_camera_origin.z);
   const float dot = view.view_forward.x * previous.view_forward.x + view.view_forward.y * previous.view_forward.y + view.view_forward.z * previous.view_forward.z;
   return !previous.size.x || dx * dx + dy * dy + dz * dz > CAMERA_CUT_DIST_CM_SQ || dot < CAMERA_CUT_COS_ANGLE;
}

// `view` as the pass uses it. None if the pass has no View, or not one of the output's shape.
std::optional<View> Publish(const State& state, std::optional<View> view, uint32_t shader_hash, uint2 output)
{
   if (!view)
   {
      if (!g_logged_missing.exchange(true, std::memory_order_relaxed))
         Log::Warning("UE::ViewBuffer: no readable View bound to TAA shader 0x{:08X}", shader_hash);
      return std::nullopt;
   }
   const uint2 size = view->size;
   if (std::abs(float(size.x) * output.y / (float(size.y) * output.x) - 1.f) > 0.025f)
      return std::nullopt;
   {
      std::scoped_lock lock(state.mutex);
      view->camera.camera_cut |= IsCameraCut(*view, state.previous);
   }
   g_width.store(size.x, std::memory_order_relaxed);
   g_height.store(size.y, std::memory_order_relaxed);
   g_has_fg_matrices.store(view->camera.has_matrices, std::memory_order_relaxed);
   if (!g_resolved.exchange(true, std::memory_order_relaxed))
      Log::Info("UE::ViewBuffer: read the View bound to TAA shader 0x{:08X} ({}x{}, fg_matrices={})", shader_hash, size.x, size.y, view->camera.has_matrices);
   return view;
}
} // namespace

bool Install()
{
#if defined(_M_X64)
   std::scoped_lock lock(g_install_mutex);
   if (g_install_attempted)
      return g_active.load(std::memory_order_relaxed);
   g_install_attempted = true;

   const auto meta = FindViewMetadata(GetSections(GetModuleHandleW(nullptr)));
   if (!meta)
   {
      g_install_error = "FViewUniformShaderParameters metadata not found";
      Log::Warning("UE::ViewBuffer: {}", g_install_error);
      return false;
   }

   g_offsets = meta->offsets;
   g_members = meta->member_count;
   g_active.store(true, std::memory_order_release);
   const auto format_offset = [](int32_t offset) { return offset >= 0 ? std::format("+0x{:X}", offset) : std::string("none"); };
   Log::Info("UE::ViewBuffer: found 'View' ({}, {}B, {}B used, {} members; ViewToClip={}, ClipToPrev={}, ViewSize={}, BufSize={}, W2V={}, MipBias={})",
      meta->is_shader_parameters_metadata ? "FShaderParametersMetadata" : "FUniformBufferStruct", g_offsets.size, g_offsets.used_size, g_members,
      format_offset(g_offsets.view_to_clip), format_offset(g_offsets.clip_to_prev_clip), format_offset(g_offsets.view_size_and_inv_size),
      format_offset(g_offsets.buffer_size_and_inv_size), format_offset(g_offsets.translated_world_to_view), format_offset(g_offsets.material_texture_mip_bias));
   return true;
#else
   return false;
#endif
}

void OnInitBuffer(ID3D11Device*, const D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Buffer* buffer)
{
   if (g_active.load(std::memory_order_acquire) && initial_data && initial_data->pSysMem && CanHoldView(desc))
      KeepContents(buffer, static_cast<const std::byte*>(initial_data->pSysMem));
}

void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   if (!g_active.load(std::memory_order_acquire) || type == D3D11_MAP_READ || !mapped.pData)
      return;
   D3D11_RESOURCE_DIMENSION dimension;
   resource->GetType(&dimension);
   if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
      return;
   D3D11_BUFFER_DESC desc;
   static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
   if (CanHoldView(desc) && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
      mapped_buffer = {resource, static_cast<const std::byte*>(mapped.pData)};
}

bool OnUnmap(ID3D11DeviceContext*, ID3D11Resource* resource, UINT)
{
   if (mapped_buffer.resource == resource)
   {
      KeepContents(resource, mapped_buffer.contents);
      mapped_buffer = {};
   }
   return false;
}

std::optional<View> Resolve(const State& state, ID3D11DeviceContext* context, ShaderStage stage, uint32_t shader_hash, uint2 output)
{
   if (!g_active.load(std::memory_order_acquire) || !output.x || !output.y)
      return std::nullopt;
   // Slots the shader doesn't declare can still have an earlier pass' View
   const Shaders::Database::Shader* shader = Shaders::Database::Find(shader_hash);
   std::optional<View> view;
   for (UINT slot = 0; shader && slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT && !view; ++slot)
   {
      if (!shader->declared.HasCBV(slot))
         continue;
      ComPtr<ID3D11Buffer> buffer;
      if (stage == ShaderStage::Compute)
         context->CSGetConstantBuffers(slot, 1, &buffer);
      else
         context->PSGetConstantBuffers(slot, 1, &buffer);
      const ViewContents* kept = buffer ? Hooks::Lifetime::GetState<ViewContents>(buffer.Get()) : nullptr;
      if (kept && !kept->bytes.empty())
         view = ExtractView(kept->bytes.data());
   }
   return Publish(state, view, shader_hash, output);
}

std::optional<View> Resolve(const State& state, ID3D12GraphicsCommandList* command_list, ShaderStage stage, uint32_t shader_hash, uint2 output)
{
   if (!g_active.load(std::memory_order_acquire) || !output.x || !output.y)
      return std::nullopt;
   std::optional<View> view;
   for (UINT slot = 0; slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT && !view; ++slot)
   {
      const auto bound = Resources::Database::D3D12::FindBoundCBuffer(command_list, stage, slot);
      if (bound && bound->mapped && bound->size >= g_offsets.used_size)
         view = ExtractView(bound->mapped);
   }
   return Publish(state, view, shader_hash, output);
}

void Present(State& state)
{
   std::scoped_lock lock(state.mutex);
   state.previous = state.current;
}

std::string GetStatus()
{
   if (!g_active.load(std::memory_order_acquire))
   {
      std::scoped_lock lock(g_install_mutex);
      return g_install_error.empty() ? "Waiting" : std::format("Off ({})", g_install_error);
   }
   const std::string size = std::format("{}B, {} members", g_offsets.size, g_members);
   if (!g_resolved.load(std::memory_order_relaxed))
      return std::format("Waiting for TAA ({})", size);
   return std::format("Bound ({}, {}x{}, fg={})", size, g_width.load(std::memory_order_relaxed), g_height.load(std::memory_order_relaxed),
      g_has_fg_matrices.load(std::memory_order_relaxed) ? "yes" : "no");
}
} // namespace ViewBuffer
} // namespace UE
} // namespace Engine
} // namespace Luma
