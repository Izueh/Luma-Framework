#if !defined(_WIN64) || defined(UE3_OFFLINE)
#include "UE3Discovery.hpp"
#include <algorithm>
#include <charconv>
#include <cstring>
#ifndef UE3_OFFLINE
#include <Windows.h>
#endif

namespace Luma::Engine::UE3 {
namespace {

using Bytes = const uint8_t*;

uint32_t Word(Bytes p)
{
   uint32_t value;
   std::memcpy(&value, p, 4);
   return value;
}

bool Is(Bytes p, std::initializer_list<uint8_t> bytes)
{
   return std::equal(bytes.begin(), bytes.end(), p);
}

template <class F>
void Scan(const UE3Discovery& image, uint8_t opcode, size_t before, size_t after, F visit)
{
   for (const auto& [base, bytes, code] : image.regions)
   {
      if (!code || bytes.size() < before + after)
         continue;
      const auto* p = bytes.data() + before;
      const auto* end = bytes.data() + bytes.size() - after + 1;
      while (p < end)
      {
         p = static_cast<Bytes>(std::memchr(p, opcode, size_t(end - p)));
         if (!p)
            break;
         visit(base + uint32_t(p - bytes.data()), p);
         ++p;
      }
   }
}
} // namespace

#ifndef UE3_OFFLINE
UE3Discovery UE3Discovery::MainModule()
{
   UE3Discovery image;
   auto base = uintptr_t(GetModuleHandleW(nullptr));
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   const auto end = base + nt->OptionalHeader.SizeOfImage;
   for (auto cursor = base; cursor < end;)
   {
      MEMORY_BASIC_INFORMATION info{};
      if (!VirtualQuery(reinterpret_cast<void*>(cursor), &info, sizeof(info)))
         break;
      const auto next = (std::min)(end, uintptr_t(info.BaseAddress) + info.RegionSize);
      if (next <= cursor)
         break;
      if (info.State == MEM_COMMIT && !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
      {
         const bool code = (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
         image.regions.push_back({cursor, {reinterpret_cast<Bytes>(cursor), next - cursor}, code});
      }
      cursor = next;
   }
   return image;
}
#endif

Bytes UE3Discovery::At(uint32_t address, size_t length, bool code) const
{
   for (const auto& r : regions)
      if ((!code || r.executable) && address >= r.address && uint64_t(address - r.address) + length <= r.bytes.size())
         return r.bytes.data() + (address - r.address);
   return nullptr;
}

uint32_t UE3Discovery::Unique(Site site) const
{
   std::vector<int> pattern;
   auto s = site.pattern;
   while (!s.empty())
   {
      auto token = s.substr(0, s.find(' '));
      int value = -1;
      if (token != "??")
      {
         if (token.size() != 2)
            return 0;
         auto result = std::from_chars(token.data(), token.data() + 2, value, 16);
         if (result.ec != std::errc{} || result.ptr != token.data() + 2)
            return 0;
      }
      pattern.push_back(value);
      s.remove_prefix((std::min)(s.size(), token.size() + 1));
   }
   if (pattern.empty() || pattern.front() < 0)
      return 0;
   uint32_t hit = 0, count = 0;
   Scan(*this, uint8_t(pattern.front()), 0, pattern.size(), [&](uint32_t va, Bytes p) {
      if (std::equal(pattern.begin(), pattern.end(), p, [](int a, int b) { return a < 0 || a == b; }))
         hit = va, ++count;
   });
   return count == 1 ? hit : 0;
}

bool UE3Discovery::FindScreenScale(DiscoveredLayout& out) const
{
   unsigned hits = 0;
   Scan(*this, 0xB9, 0, 13, [&](uint32_t va, Bytes p) {
      if (p[5] != 0xE8 || !(p[10] == 0xA1 || Is(p + 10, {0x8B, 0x15}) || Is(p + 10, {0x0F, 0x57})))
         return;
      const auto fn = va + 10 + Word(p + 6);
      auto f = At(fn, 112, true);
      if (!f)
         return;
      if (Is(f, {0x55, 0x8B, 0xEC}))
         f += Is(f + 3, {0x83, 0xE4, 0xF0, 0x83, 0xEC}) ? 9 : 3;
      if (!Is(f, {0xF3, 0x0F, 0x10, 5}))
         return;
      const auto field = Word(f + 4), receiver = Word(p + 1);
      if (!At(field, 4) || !At(receiver, 4) || field - receiver >= 0x10000)
         return;
      bool compare = false, multiply = false;
      for (int j = 8; j < 90; ++j)
      {
         if (Is(f + j, {0x0F, 0x2E, 5}))
            if (auto v = At(Word(f + j + 3), 4))
               compare |= Word(v) == 0x42C80000;
         if (Is(f + j, {0xF3, 0x0F, 0x59, 5}))
            if (auto v = At(Word(f + j + 4), 4))
               multiply |= Word(v) == 0x3C23D70A;
      }
      if (compare && multiply)
      {
         ++hits;
         out.scale = va;
         out.scale_function = fn;
         out.receiver = receiver;
         out.screen_percentage = field;
         out.percentage = field - receiver;
      }
   });
   return hits == 1;
}

bool UE3Discovery::FindSceneViewCtor(DiscoveredLayout& out) const
{
   unsigned hits = 0;
   for (uint32_t va = out.scale + 10; va < out.scale + 1536; ++va)
   {
      auto call = At(va, 5, true);
      if (!call || *call != 0xE8)
         continue;
      const auto fn = va + 5 + Word(call + 1);
      auto f = At(fn, 320, true);
      if (!f)
         continue;
      for (int j = 64; j < 280; ++j)
      {
         auto a = f + j;
         if (*a != 0x8D || (a[1] & 0xF8) != 0x78 || !a[2] || (a[2] & 15))
            continue;
         auto copy = a + 3;
         if (Is(copy, {0x89, 0x7D}))
            copy += 3;
         if (!Is(copy, {0xB9, 16, 0, 0, 0, 0xF3, 0xA5, 0x8B}) || (copy[8] != 0x75 && copy[8] != 0x73))
            continue;
         auto b = copy + 10;
         if (*b != 0x8D || b[1] != a[1] + 64 || Word(b + 2) != a[2] + 64u || !Is(b + 6, {0xB9, 16, 0, 0, 0}))
            continue;
         if (!Is(b + 11, {0xF3, 0xA5}) && !(Is(b + 11, {0x89, 0x7D}) && Is(b + 14, {0xF3, 0xA5})))
            continue;
         unsigned rows = 0, rect = 0;
         for (auto q = f; q < a; ++q)
            if (Is(q, {0xF3, 0x0F, 0x11}) && q[3] == (a[1] & 0x47))
            {
               if (!rows)
                  rect = q[4];
               if (q[4] == rect + rows * 4)
                  ++rows;
            }
         if (rows != 4 || copy[9] < 28 || copy[9] % 4)
            continue;
         ++hits;
         out.constructor = fn;
         out.construct = va;
         out.projection = Word(b + 2);
         out.rect = rect;
         out.construct_arg_offset = copy[9] / 4u - 7;
      }
   }
   if (hits != 1)
      return false;
   // The constructor initializes three consecutive scale/bias components
   // to zero, followed by the next scalar argument after a four-float slot.
   if (auto ctor = At(out.constructor, 1024, true))
      for (int j = 320; j < 980; ++j)
      {
         auto q = ctor + j;
         if (Is(q, {0xF3, 0x0F, 0x11, 0x83}) && Is(q + 8, {0xF3, 0x0F, 0x11, 0x83}) &&
            Is(q + 16, {0xF3, 0x0F, 0x11, 0x83}) && Is(q + 24, {0xF3, 0x0F, 0x11, 0x8B}) &&
            Word(q + 4) + 4 == Word(q + 12) && Word(q + 4) + 8 == Word(q + 20) && Word(q + 4) + 16 == Word(q + 28))
            out.screen_position_bias = Word(q + 4);
      }
   // CalcSceneView can have multiple callers. Only select an unambiguous player bracket.
   for (uint32_t n = 1; n < 4096 && n < out.scale; ++n)
   {
      auto pad = At(out.scale - n, 3, true);
      if (!pad || !Is(pad, {0xCC, 0xCC}) || pad[2] == 0xCC)
         continue;
      unsigned callers = 0;
      Scan(*this, 0xE8, 0, 5, [&](uint32_t va, Bytes p) {
         if (va + 5 + Word(p + 1) == out.scale - n + 2 && va > out.construct && va - out.construct > 1024 && va - out.construct < 0x8000)
            ++callers, out.player = va;
      });
      if (callers != 1)
         out.player = 0;
      break;
   }
   return true;
}

bool UE3Discovery::FindVelocityPipeline(DiscoveredLayout& out) const
{
   unsigned hits = 0;
   Scan(*this, 0x68, 192, 40, [&](uint32_t va, Bytes p) {
      constexpr char16_t label[] = u"VelocityBuffer";
      if (p[5] != 0x6A || p[8] != 0x6A || p[10] != 0x51 || p[11] != 0x52)
         return;
      auto name = At(Word(p + 1), sizeof(label));
      if (!name || std::memcmp(name, label, sizeof(label)))
         return;
      for (int j = 32; j < 180; ++j)
      {
         auto branch = p - j;
         if (!Is(branch, {0x0F, 0x84}) || Word(branch + 2) < unsigned(j) || Word(branch + 2) > 1024)
            continue;
         if (!(Is(branch - 7, {0x83, 0x3D}) && !branch[-1]) && !(branch[-6] == 0x39 && (branch[-5] & 0xC7) == 5))
            continue;
         const auto global = Word(branch - (branch[-1] == 0 && branch[-7] == 0x83 ? 5 : 4));
         for (int k = 22; k < 31; ++k)
            if (Is(p + k, {0x8D, 0x8E}) || Is(p + k, {0x8B, 0x9E}))
               out.velocity_surface = Word(p + k + 2);
         out.allocation_branch = va - j;
         out.motion_blur = global;
         ++hits;
      }
   });
   if (hits != 1 || !out.velocity_surface)
      return false;
   hits = 0;
   for (uint8_t op : {uint8_t(0x39), uint8_t(0x83)})
      Scan(*this, op, 0, 140, [&](uint32_t va, Bytes p) {
         if ((p[1] & 0xC7) != 5 || Word(p + 2) != out.motion_blur)
            return;
         const unsigned cmp = op == 0x39 ? 6 : 7;
         if (p[cmp] != 0x74 || p[cmp + 1] < 8 || p[cmp + 1] > 120)
            return;
         const unsigned call = cmp + 2 + p[cmp + 1] - 5;
         if (p[call] != 0xE8 || p[call - 2] != 0x8B || (p[call - 1] & 0xF8) != 0xC8 || (p[call - 3] & 0xF8) != 0x50)
            return;
         const auto fn = va + call + 5 + Word(p + call + 1);
         auto f = At(fn, 512, true);
         if (!f)
            return;
         for (int j = 32; j < 320; ++j)
         {
            auto q = f + j;
            const bool packed = Is(q, {0x8B, 0x86}) && Is(q + 6, {0xA8, 1, 0x0F, 0x84}) && Is(q + 14, {0xA8, 4});
            if (!packed && !(Is(q, {0xF6, 0x86}) && Is(q + 6, {2, 0x0F, 0x84})))
               continue;
            unsigned views = 0;
            for (int k = 3; k <= 16 && !views; ++k)
               if ((q[-k] == 0x8B || q[-k] == 3) && (q[1 - k] & 0xC0) == 0x40 && (q[1 - k] & 7) != 4 && q[2 - k] >= 32 && q[2 - k] < 128 && !(q[2 - k] % 4))
                  views = q[2 - k];
            if (!views)
               continue;
            out.views = views;
            out.velocity_flags = Word(q + 2);
            out.velocity_enable = packed ? 1 : 2;
            out.velocity_skip = packed ? 4 : 8;
            out.gate = va;
            // Resume immediately after the blur test. Longer forms still
            // have additional visibility gates and the DPG load to execute.
            out.velocity_args = va + cmp + 2;
            out.velocity = va + call;
            out.render_velocities = fn;
            ++hits;
            break;
         }
      });
   if (hits != 1)
      return false;
   // The first target bind in the pass sets a local "started" flag.
   // Compilers use either an ESP or a frame-pointer local for it.
   auto start = At(out.render_velocities, 512, true);
   unsigned managers = 0;
   for (unsigned i = 0; i <= 492; ++i)
   {
      auto q = start + i;
      if (q[0] != 0xB9 || q[5] != 0xE8 || !At(Word(q + 1), out.velocity_surface + 4))
         continue;
      if ((Is(q + 10, {0xC7, 0x44, 0x24}) && Word(q + 14) == 1) || (Is(q + 10, {0xC7, 0x85}) && Word(q + 16) == 1))
      {
         out.targets = Word(q + 1);
         ++managers;
      }
   }
   if (managers != 1)
      return false;
   // Two loops may call the same predicate. Accept a unique branch only.
   // fld scale; fsub 1; fabs; fld epsilon; fcompi; fstp; jbe accept.
   auto pass = At(out.render_velocities, 4096, true);
   if (!pass)
      return true;
   for (unsigned i = 0; i < 4091; ++i)
   {
      if (pass[i] != 0xE8)
         continue;
      auto fn = out.render_velocities + i + 5 + Word(pass + i + 1);
      auto body = At(fn, 256, true);
      if (!body)
         continue;
      for (unsigned j = 0; j < 224; ++j)
      {
         auto q = body + j;
         if (q[0] != 0xD9 || (q[1] & 0xF8) != 0x80 || !Is(q + 6, {0xD8, 0x25}) ||
            !Is(q + 12, {0xD9, 0xE1, 0xD9, 5}) || !Is(q + 20, {0xDF, 0xF1, 0xDD, 0xD8, 0x76}))
            continue;
         auto one = At(Word(q + 8), 4);
         auto epsilon = At(Word(q + 16), 4);
         if (!one || Word(one) != 0x3F800000 || !epsilon || Word(epsilon) >= 0x3F800000)
            continue;
         const auto candidate = fn + j + 24;
         auto accept = At(candidate + 2 + int8_t(q[25]), 8, true);
         if (!accept)
            continue;
         for (unsigned pops = 0; pops < 2 && (*accept & 0xF8) == 0x58; ++pops)
            ++accept;
         if (*accept != 0xB8 || Word(accept + 1) != 1)
            continue;
         if (out.eligibility && out.eligibility != candidate)
         {
            out.eligibility = 0;
            return true;
         }
         out.eligibility = candidate;
      }
   }
   return true;
}

bool UE3Discovery::FindResolveToPost(DiscoveredLayout& out) const
{
   unsigned hits = 0;
   Scan(*this, 0xE8, 48, 18, [&](uint32_t va, Bytes p) {
      const int push = p[5] == 0x6A && !p[6] ? 7 : 6;
      if ((push == 6 && (p[5] & 0xF8) != 0x50) || p[push] != 0x6A || !p[push + 1] || p[push + 1] > 8 ||
         p[push + 2] != 0x8B || (p[push + 3] & 0xF8) != 0xC8 || p[push + 4] != 0xE8)
         return;
      for (int k = 5; k <= 48; ++k)
         if (p[-k] == 0xB9 && Word(p - k + 1) == out.targets)
         {
            out.resolve = va;
            out.post = va + push + 4;
            out.post_dpg = p[push + 1];
            out.txaa = k >= 7 && p[-1] == 0x50 && p[-2] == 0x52 && p[-k + 5] == 0xC7;
            ++hits;
            break;
         }
   });
   return hits == 1;
}

bool UE3Discovery::FindInitViews(DiscoveredLayout& out) const
{
   unsigned hits = 0;
   Scan(*this, 0xB9, 1, 32, [&](uint32_t va, Bytes p) {
      if ((p[-1] & 0xF8) != 0x50 || Word(p + 1) != out.targets || p[5] != 0xE8)
         return;
      int n = 10;
      if (p[n] == 0x89 && (p[n + 1] & 0xC7) == 5 && Word(p + n + 2) - out.targets < 64)
         n += 6;
      if (p[n] == 0x39 && p[n + 2] + 8u == out.views && Is(p + n + 3, {0x75, 7}))
         n += 5;
      if (p[n] != 0x8B || (p[n + 1] & 0xF8) != 0xC8 || p[n + 2] != 0xE8 || !At(va + n + 7 + Word(p + n + 3), 1, true))
         return;
      out.init_views = va + n + 2;
      out.renderer_reg = p[n + 1] & 7;
      ++hits;
   });
   return hits == 1;
}
} // namespace Luma::Engine::UE3
#endif
