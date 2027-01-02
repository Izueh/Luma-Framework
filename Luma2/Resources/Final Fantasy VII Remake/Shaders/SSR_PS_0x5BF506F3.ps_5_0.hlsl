// Luma: screen-space reflection tracer (0x5BF506F3), from the pak corpus decompile (Research/ShaderCorpus/hlsl).
// Keep the game's ray direction, trace length, velocity reprojection and premultiplied output.
// SSR_TRACER 0: reference linear march with a fixed half-step start.
// SSR_TRACER 1: deterministic hierarchical trace over the closest-depth HZB (t5), then bisection on full-res depth (t4).
#include "Includes/Common.hlsl"
// The decompiler writes HLSL 2021 select(); fxc (SM 5) has the scalar ternary.
#define select(c, a, b) ((c) ? (a) : (b))
#ifndef SSR_TRACER
#define SSR_TRACER 1
#endif
#ifndef SSR_MAX_ITERATIONS
#define SSR_MAX_ITERATIONS 64
#endif
#ifndef SSR_MAX_LEVEL
#define SSR_MAX_LEVEL 7
#endif
#ifndef SSR_THICKNESS_SCALE
#define SSR_THICKNESS_SCALE 1.0
#endif
// Hair (shading model 7): share of the screen-space reflection it keeps, always through the widest glossy footprint,
// so nearby objects tint it without mirroring. The rest stays with the reflection captures. 0 skips hair.
#ifndef SSR_HAIR_WEIGHT
#define SSR_HAIR_WEIGHT 0.25
#endif
// Glossy footprint for the reflected colour (see SSR_CONE below): 0 is the game's point sample.
#ifndef SSR_CONE
#define SSR_CONE 1
#endif
#ifndef SSR_CONE_SCALE
#define SSR_CONE_SCALE 1.0
#endif
#ifndef SSR_CONE_MAX_PX
#define SSR_CONE_MAX_PX 8.0
#endif
#ifndef SSR_REFINE
#define SSR_REFINE 1
#endif

Texture3D<float4> T0 : register(t0);

Texture2D<float4> T1 : register(t1);

Texture2D<float4> T2 : register(t2);

Texture2D<float4> T3 : register(t3);

Texture2D<float4> T4 : register(t4);

Texture2D<float4> T5 : register(t5);

Texture2D<float4> T6 : register(t6);

Texture2D<float4> T7 : register(t7);

Texture2D<float4> T8 : register(t8);

cbuffer CB0 : register(b0) {
  float CB0_018x : packoffset(c018.x);
  float CB0_018y : packoffset(c018.y);
  float CB0_018z : packoffset(c018.z);
  float CB0_018w : packoffset(c018.w);
  float CB0_019x : packoffset(c019.x);
  int CB0_019y : packoffset(c019.y);
  int CB0_019z : packoffset(c019.z);
  float CB0_020y : packoffset(c020.y);
};

cbuffer CB1 : register(b1) {
  float CB1_000x : packoffset(c000.x);
  float CB1_000y : packoffset(c000.y);
  float CB1_000z : packoffset(c000.z);
  float CB1_000w : packoffset(c000.w);
  float CB1_001x : packoffset(c001.x);
  float CB1_001y : packoffset(c001.y);
  float CB1_001z : packoffset(c001.z);
  float CB1_001w : packoffset(c001.w);
  float CB1_002x : packoffset(c002.x);
  float CB1_002y : packoffset(c002.y);
  float CB1_002z : packoffset(c002.z);
  float CB1_002w : packoffset(c002.w);
  float CB1_003x : packoffset(c003.x);
  float CB1_003y : packoffset(c003.y);
  float CB1_003z : packoffset(c003.z);
  float CB1_003w : packoffset(c003.w);
  float CB1_024x : packoffset(c024.x);
  float CB1_024y : packoffset(c024.y);
  float CB1_024w : packoffset(c024.w);
  float CB1_026z : packoffset(c026.z);
  float CB1_026w : packoffset(c026.w);
  float CB1_044x : packoffset(c044.x);
  float CB1_044y : packoffset(c044.y);
  float CB1_044z : packoffset(c044.z);
  float CB1_045x : packoffset(c045.x);
  float CB1_045y : packoffset(c045.y);
  float CB1_045z : packoffset(c045.z);
  float CB1_046x : packoffset(c046.x);
  float CB1_046y : packoffset(c046.y);
  float CB1_046z : packoffset(c046.z);
  float CB1_047x : packoffset(c047.x);
  float CB1_047y : packoffset(c047.y);
  float CB1_047z : packoffset(c047.z);
  float CB1_057x : packoffset(c057.x);
  float CB1_057y : packoffset(c057.y);
  float CB1_057z : packoffset(c057.z);
  float CB1_057w : packoffset(c057.w);
  float CB1_058x : packoffset(c058.x);
  float CB1_058y : packoffset(c058.y);
  float CB1_058z : packoffset(c058.z);
  float CB1_058w : packoffset(c058.w);
  float CB1_060x : packoffset(c060.x);
  float CB1_060y : packoffset(c060.y);
  float CB1_060z : packoffset(c060.z);
  float CB1_114x : packoffset(c114.x);
  float CB1_114y : packoffset(c114.y);
  float CB1_114w : packoffset(c114.w);
  float CB1_115x : packoffset(c115.x);
  float CB1_115y : packoffset(c115.y);
  float CB1_115w : packoffset(c115.w);
  float CB1_116x : packoffset(c116.x);
  float CB1_116y : packoffset(c116.y);
  float CB1_116w : packoffset(c116.w);
  float CB1_117x : packoffset(c117.x);
  float CB1_117y : packoffset(c117.y);
  float CB1_117w : packoffset(c117.w);
  float CB1_121x : packoffset(c121.x);
  float CB1_121y : packoffset(c121.y);
  float CB1_122x : packoffset(c122.x);
  float CB1_122y : packoffset(c122.y);
  float CB1_122z : packoffset(c122.z);
  float CB1_122w : packoffset(c122.w);
  float CB1_123x : packoffset(c123.x);
  float CB1_123y : packoffset(c123.y);
  float CB1_123z : packoffset(c123.z);
  float CB1_123w : packoffset(c123.w);
  float CB1_124x : packoffset(c124.x);
  float CB1_124y : packoffset(c124.y);
  float CB1_125x : packoffset(c125.x);
  float CB1_125y : packoffset(c125.y);
  float CB1_126x : packoffset(c126.x);
  float CB1_126y : packoffset(c126.y);
  float CB1_128x : packoffset(c128.x);
  int CB1_139z : packoffset(c139.z);
};

float SsrLuma(float3 color)
{
  return max(0.0f, dot(color, float3(0.2126f, 0.7152f, 0.0722f)));
}

float SsrLinearDepth(float z)
{
  return mad(z, CB1_057x, CB1_057y) + rcp(max(mad(z, CB1_057z, -CB1_057w), 1e-8f));
}

#if SSR_TRACER != 0
bool SsrWithinThickness(float rayZ, float surfaceZ)
{
  const float hitDepth = SsrLinearDepth(surfaceZ);
  const float thickness = max(1.0f, hitDepth * 0.01f) * SSR_THICKNESS_SCALE;
  return rayZ > 0.0f && SsrLinearDepth(rayZ) - hitDepth <= thickness;
}

// Full-resolution device depth (t4) under an HZB uv of this shader's ray.
float SsrFullDepth(float2 uvHzb)
{
  const float2 ndc = float2(mad(uvHzb.x * CB0_018z, 2.0f, -1.0f), mad(uvHzb.y * CB0_018w, -2.0f, 1.0f));
  const int2 px = int2(clamp(mad(ndc * float2(0.5f, -0.5f), 1.0f, 0.5f) * float2(CB1_122x, CB1_122y) + float2(CB1_121x, CB1_121y),
    float2(CB1_121x, CB1_121y), float2(CB1_121x + CB1_122x - 1.0f, CB1_121y + CB1_122y - 1.0f)));
  return T4.Load(int3(px, 0)).x;
}
#endif

float4 main(
  float4 TEXCOORD : TEXCOORD,
  noperspective float4 SV_Position : SV_Position
) : SV_Target {
  float4 _167;
  float4 _20;
  float4 _205;
  float4 _28;
  float4 _409;
  float4 _55;
  float4 _583;
  float4 _638;
  float4 _645;
  float4 SV_Target;
  uint _18 = uint(SV_Position.x + CB1_121x);
  uint _19 = uint(SV_Position.y + CB1_121y);
   _20 = T2.Load(int3(_18, _19, 0));
  int _25 = (uint)(uint(mad(_20.w, 255.0f, 0.5f))) & 15;
  float _192;
  float _193;
  float _194;
  float _386;
  int _387;
  float _388;
  float _389;
  float _390;
  float _391;
  float _451;
  float _452;
  float _453;
  float _454;
  // Hair (shading model 7) is strand-shaded: the game gives it a fixed 0.48 roughness mirror, which with a tracer that
  // hits paints the background onto the hair. SSR_HAIR_WEIGHT keeps a blurred share of it.
  const bool isHair = _25 == 7;
  if (_25 != 0 && !(isHair && SSR_HAIR_WEIGHT <= 0.0)) {
     _28 = T1.Load(int3(_18, _19, 0));
    float _33 = mad(_28.x, 2.0f, -1.0f);
    float _34 = mad(_28.y, 2.0f, -1.0f);
    float _35 = mad(_28.z, 2.0f, -1.0f);
    float _37 = rsqrt(dot(float3(_33, _34, _35), float3(_33, _34, _35)));
    float _38 = _37 * _33;
    float _39 = _37 * _34;
    float _40 = _37 * _35;
    float _54 = asfloat(select((_25 == 3), asint(dot(float2(0.8500000238418579f, 0.15000000596046448f), float2((_20.z * 1.0f), (_20.z * 0.5770000219345093f)))), select((_25 == 7), 1056293519, select((_25 == 8), 1065353216, asint(_20.z)))));
     _55 = T4.Load(int3(_18, _19, 0));
    float _69 = (1.0f / mad(_55.x, CB1_057z, (-0.0f - CB1_057w))) + mad(_55.x, CB1_057x, CB1_057y);
    float _84 = mad(((SV_Position.x + (-0.0f - CB1_121x)) * CB1_122z), 2.0f, -1.0f);
    float _85 = mad(((SV_Position.y + (-0.0f - CB1_121y)) * CB1_122w), -2.0f, 1.0f);
    float _86 = _69 * _84;
    float _87 = _69 * _85;
    float _113 = mad(_69, CB1_046x, mad(_86, CB1_044x, (_87 * CB1_045x))) + CB1_047x;
    float _114 = mad(_69, CB1_046y, mad(_86, CB1_044y, (_87 * CB1_045y))) + CB1_047y;
    float _115 = mad(_69, CB1_046z, mad(_86, CB1_044z, (_87 * CB1_045z))) + CB1_047z;
    float _123 = (-0.0f - _113) + CB1_060x;
    float _124 = (-0.0f - _114) + CB1_060y;
    float _125 = (-0.0f - _115) + CB1_060z;
    float _127 = rsqrt(dot(float3(_123, _124, _125), float3(_123, _124, _125)));
    float _128 = _127 * _123;
    float _129 = _127 * _124;
    float _130 = _127 * _125;
    float _134 = dot(float3(_38, _39, _40), float3(_128, _129, _130));
    float _138 = mad((_38 + _38), _134, (-0.0f - _128));
    float _139 = mad((_39 + _39), _134, (-0.0f - _129));
    float _140 = mad((_40 + _40), _134, (-0.0f - _130));
    float _142 = rsqrt(dot(float3(_138, _139, _140), float3(_138, _139, _140)));
    float _143 = _142 * _138;
    float _144 = _142 * _139;
    float _145 = _142 * _140;
    float _146 = _54 * _54;
    float _147 = _54 * _146;
    float _154 = mad(_147, mad(_33, _37, (-0.0f - _143)), _143);
    float _155 = mad(_147, mad(_34, _37, (-0.0f - _144)), _144);
    float _156 = mad(_147, mad(_35, _37, (-0.0f - _145)), _145);
    float _158 = rsqrt(dot(float3(_154, _155, _156), float3(_154, _155, _156)));
    float _159 = _158 * _154;
    float _160 = _158 * _155;
    float _161 = _158 * _156;
    {
      if ((int((bool)(bool)(_25 == 5)) | int((bool)(bool)(_25 == 1))) != 0) {
         _167 = T3.Load(int3(_18, _19, 0));
        float _171 = mad(_167.x, 2.0f, -1.0f);
        float _172 = mad(_167.y, 2.0f, -1.0f);
        float _173 = mad(_167.z, 2.0f, -1.0f);
        float _175 = rsqrt(dot(float3(_171, _172, _173), float3(_171, _172, _173)));
        float _176 = _175 * _171;
        float _177 = _175 * _172;
        float _178 = _175 * _173;
        float _179 = dot(float3(_176, _177, _178), float3(_159, _160, _161));
        float _182 = (-0.0f - _179) + abs(_179);
        float _183 = mad(_182, _176, _159);
        float _184 = mad(_182, _177, _160);
        float _185 = mad(_182, _178, _161);
        float _187 = rsqrt(dot(float3(_183, _184, _185), float3(_183, _184, _185)));
        _192 = (_187 * _183);
        _193 = (_187 * _184);
        _194 = (_187 * _185);
      } else {
        _192 = _159;
        _193 = _160;
        _194 = _161;
      }
#if SSR_TRACER == 0
       _205 = 0.5f;
#endif
      float _209 = (1.0f / max(_146, 9.999999747378752e-06f)) * 10.0f;
      float _242 = mad(_115, CB1_002x, mad(_113, CB1_000x, (_114 * CB1_001x))) + CB1_003x;
      float _243 = mad(_115, CB1_002y, mad(_113, CB1_000y, (_114 * CB1_001y))) + CB1_003y;
      float _244 = mad(_115, CB1_002z, mad(_113, CB1_000z, (_114 * CB1_001z))) + CB1_003z;
      float _245 = mad(_115, CB1_002w, mad(_113, CB1_000w, (_114 * CB1_001w))) + CB1_003w;
      float _246 = _69 * _192;
      float _247 = _69 * _193;
      float _248 = _69 * _194;
      float _279 = _245 + mad(_248, CB1_002w, mad(_246, CB1_000w, (_247 * CB1_001w)));
      float _286 = mad(_209, CB1_024w, _245);
      float _292 = _242 / _245;
      float _293 = _243 / _245;
      float _294 = _244 / _245;
      float _304 = (-0.0f - _292) + ((_242 + mad(_248, CB1_002x, mad(_246, CB1_000x, (_247 * CB1_001x)))) / _279);
      float _305 = (-0.0f - _293) + ((_243 + mad(_248, CB1_002y, mad(_246, CB1_000y, (_247 * CB1_001y)))) / _279);
      float _309 = (-0.0f - _292) + (mad(_209, CB1_024x, _242) / _286);
      float _310 = (-0.0f - _293) + (mad(_209, CB1_024y, _243) / _286);
      float _312 = sqrt(dot(float2(_304, _305), float2(_304, _305)));
      float _313 = _312 * 0.5f;
      float _316 = -0.0f - _312;
      float _333 = min(((abs(_305) + (-0.0f - max(mad(_316, 0.5f, abs(mad(_293, _313, _305))), 0.0f))) / abs(_305)), ((abs(_304) + (-0.0f - max(mad(_316, 0.5f, abs(mad(_292, _313, _304))), 0.0f))) / abs(_304)));
      float _337 = (_304 * _333) / _313;
      float _338 = (_305 * _333) / _313;
      float _339 = (((-0.0f - _294) + ((_244 + mad(_248, CB1_002z, mad(_246, CB1_000z, (_247 * CB1_001z)))) / _279)) * _333) / _313;
      float _358 = mad(_292, 0.5f, 0.5f) * CB0_018x;
      float _359 = mad(_293, -0.5f, 0.5f) * CB0_018y;
      float _365 = (_337 * CB0_018x) * 0.0625f;
      float _366 = (_338 * CB0_018y) * -0.0625f;
      float _367 = _339 * 0.125f;
      float _371 = max(((-0.0f - (mad(_69, CB1_026z, _244) / mad(_69, CB1_026w, _245))) + _294), abs(_339));
#if SSR_TRACER == 0
      uint2 _373; T5.GetDimensions(_373.x, _373.y);
      float _375 = float((uint)_373.x);
      float _377 = float((uint)_373.y);
      _386 = (0.0f - 0.0f);
      _387 = 0;
      _388 = (0.0f - 0.0f);
      _389 = (0.0f - 0.0f);
      _390 = (0.0f - 0.0f);
      _391 = (0.0f - 0.0f);
      while(true) {
        {
          if (!((uint)asint(_391) >= (uint)max(min((uint)(uint(ceil(mad(min(((1.0f / max(sqrt(dot(float2(_337, _338), float2(_337, _338))), 9.999999747378752e-05f)) * sqrt(dot(float2(_309, _310), float2(_309, _310)))), 1.0f), 8.0f, _205.x)))), 8), 1))) {
            float _397 = _205.x + float((uint)(int)(asint(_391)));
             _409 = T5.Load(int3((uint)(uint(min((_375 + -1.0f), max((_375 * mad(_365, _397, _358)), 0.0f)))), (uint)(uint(min((_377 + -1.0f), max((_377 * mad(_366, _397, _359)), 0.0f)))), 0));
            float _412 = (-0.0f - _409.x) + mad(_367, _397, _294);
            {
              if (!(abs(mad((-0.0f - _371), 0.125f, (-0.0f - _412))) < (_371 * 0.125f))) {
                _386 = (0.0f - 0.0f);
                _387 = asint(_412);
                _388 = (0.0f - 0.0f);
                _389 = (0.0f - 0.0f);
                _390 = (0.0f - 0.0f);
                _391 = asfloat(((uint)((int)(asint(_391)) + 1u)));
                continue;
              }
              float _425 = asfloat(select((asint(_391) != 0), _387, asint(mad((-0.0f - _339), 0.125f, _412))));
              float _431 = saturate(_425 / ((-0.0f - _412) + _425)) + (_397 + -1.0f);
              float _432 = abs(_431);
              float _438 = min((abs(_431) * 0.125f), 1.0f);
              _451 = mad((-0.0f - _438), _438, 1.0f);
              _452 = mad(_365, _432, _358);
              _453 = mad(_366, _432, _359);
              _454 = mad(_367, _432, _294);
            }
          } else {
            _451 = _386;
            _452 = _388;
            _453 = _389;
            _454 = _390;
          }
#else
      // ---- Luma: deterministic hierarchical trace over the closest-depth HZB (t5, max of reversed-Z device depth) ----
      // The game's ray parameterisation is kept: t is in units of its 8-step march (t = 8 is the screen-clipped ray end),
      // the HZB uv of a point is (_358, _359) + t * (_365, _366) and its device z is _294 + t * _367.
      {
        {
          uint hzbW, hzbH, hzbLevels;
          T5.GetDimensions(0, hzbW, hzbH, hzbLevels);
          const float2 hzbSize = float2(hzbW, hzbH);
          const float2 p0 = float2(_358, _359) * hzbSize;           // mip 0 texels
          const float2 dp = float2(_365, _366) * hzbSize;           // texels per unit t
          const float z0 = _294;
          const float dz = _367;
          const float dpLen = max(length(dp), 1e-6f);
          // The game's trace length: the roughness-limited distance over the screen-clipped ray, in 1/8 steps.
          const float tMax = 8.0f * min((1.0f / max(length(float2(_337, _338)), 9.999999747378752e-05f)) * length(float2(_309, _310)), 1.0f);
          const int maxLevel = (int)min(hzbLevels, (uint)SSR_MAX_LEVEL + 1u) - 1;
          const float2 dirStep = float2(dp.x >= 0.0f ? 1.0f : 0.0f, dp.y >= 0.0f ? 1.0f : 0.0f);
          const float2 invDp = float2(abs(dp.x) > 1e-6f ? 1.0f / dp.x : 1e30f, abs(dp.y) > 1e-6f ? 1.0f / dp.y : 1e30f);
          const float tEps = 0.01f / max(max(abs(dp.x), abs(dp.y)), 1e-6f);  // a hundredth of a texel

          // Start once the ray has left the source pixel's 2x2 footprint (one mip 0 texel), as the game's first sample does on average.
          float t = min(1.0f / max(max(abs(dp.x), abs(dp.y)), 1e-6f), tMax);
          int level = 0;
          float tHit = -1.0f;
          // A hit needs a crossing: the ray must have been seen in front of the depth buffer first. A normal-mapped
          // reflection that dips under its own surface starts behind it and would otherwise hit its own neighbours.
          bool seenFront = false;
          [loop]
          for (uint it = 0; it < SSR_MAX_ITERATIONS && t < tMax; ++it)
          {
            const float cellSize = exp2((float)level);
            const float2 p = p0 + dp * t;
            const float2 cell = floor(p / cellSize);
            const float2 tb = ((cell + dirStep) * cellSize - p0) * invDp;
            const float tExit = min(min(tb.x, tb.y), tMax);
            const float zc = T5.Load(int3(int2(cell), level)).x;    // closest surface in the cell
            const float zEnter = z0 + dz * t;
            const float zExit = z0 + dz * tExit;
            if (min(zEnter, zExit) > zc)
            {
              // The whole segment is in front of every surface in the cell: skip it and widen.
              t = tExit + tEps;
              level = min(level + 1, maxLevel);
              seenFront = true;
              continue;
            }
            // The ray reaches behind the cell's closest surface: where it crosses.
            const float tCross = (zEnter > zc && dz < 0.0f) ? max(t, (zc - z0) / dz) : t;
            if (level > 0)
            {
              t = tCross;
              --level;
              continue;
            }
            // The HZB texel is the closest of 2x2 pixels, so a ray grazing the surface it left would hit that surface's
            // nearer neighbours. Confirm against full-resolution depth at the crossing and at the cell exit.
            [unroll]
            for (int s = 0; s < 2; ++s)
            {
              const float ts = s == 0 ? tCross : max(tCross, tExit - tEps);
              const float zr = z0 + dz * ts;
              const float zs = SsrFullDepth(float2(_358, _359) + float2(_365, _366) * ts);
              if (zr > zs)
                seenFront = true;
              else if (seenFront && SsrWithinThickness(zr, zs))
              {
                tHit = ts;
                break;
              }
            }
            if (tHit >= 0.0f)
              break;
            // In front of every pixel here, or behind them by more than the thickness: the ray passes.
            t = tExit + tEps;
          }

#if SSR_REFINE
          if (tHit >= 0.0f)
          {
            // Bisect the crossing against full-resolution depth over the texel before the confirmed hit.
            float ta = max(tHit - 1.0f / dpLen, 0.0f), tb2 = tHit;
            [unroll]
            for (int r = 0; r < 5; ++r)
            {
              const float tm = 0.5f * (ta + tb2);
              const float zs = SsrFullDepth(float2(_358, _359) + float2(_365, _366) * tm);
              if (z0 + dz * tm > zs) ta = tm; else tb2 = tm;
            }
            // Bisection can cross a different silhouette than the original candidate.
            const float refinedZ = SsrFullDepth(float2(_358, _359) + float2(_365, _366) * tb2);
            tHit = SsrWithinThickness(z0 + dz * tb2, refinedZ) ? tb2 : -1.0f;
          }
#endif

          if (tHit >= 0.0f)
          {
            float _432 = abs(tHit);
            float _438 = min((_432 * 0.125f), 1.0f);
            _451 = mad((-0.0f - _438), _438, 1.0f);
            _452 = mad(_365, _432, _358);
            _453 = mad(_366, _432, _359);
            _454 = mad(_367, _432, _294);
          }
          else
          {
            _451 = 0.0f;
            _452 = 0.0f;
            _453 = 0.0f;
            _454 = 0.0f;
          }
#endif
          float _460 = mad((_452 * CB0_018z), 2.0f, -1.0f);
          float _461 = mad((_453 * CB0_018w), -2.0f, 1.0f);
          {
            if (0.0f < _451) {
              float _478 = mad(_454, CB1_057x, CB1_057y) + (1.0f / mad(_454, CB1_057z, (-0.0f - CB1_057w)));
              float _479 = _478 * _460;
              float _480 = _478 * _461;
              float _506 = mad(_478, CB1_046x, mad(_479, CB1_044x, (_480 * CB1_045x))) + CB1_047x;
              float _507 = mad(_478, CB1_046y, mad(_479, CB1_044y, (_480 * CB1_045y))) + CB1_047y;
              float _508 = mad(_478, CB1_046z, mad(_479, CB1_044z, (_480 * CB1_045z))) + CB1_047z;
              float _512 = (-0.0f - _113) + _506;
              float _513 = (-0.0f - _114) + _507;
              float _514 = (-0.0f - _115) + _508;
              float _516 = sqrt(dot(float3(_512, _513, _514), float3(_512, _513, _514)));
              float _544 = mad(_454, CB1_116w, mad(_460, CB1_114w, (_461 * CB1_115w))) + CB1_117w;
               _583 = T6.Load(int3(min(int((CB1_121x + CB1_122x) + -1.0f), max(int(mad(mad(_460, CB1_058x, CB1_058w), CB1_126x, 0.5f)), int(CB1_121x))), min(int((CB1_121y + CB1_122y) + -1.0f), max(int(mad(mad(_461, CB1_058y, CB1_058z), CB1_126y, 0.5f)), int(CB1_121y))), 0));
              bool _587 = (0.0f < dot(float2(_583.x, _583.y), float2(_583.x, _583.y)));
              float _599 = asfloat(select(_587, asint(mad((-0.0f - (_583.x + -0.49999237060546875f)), 4.008016109466553f, _460)), asint(((mad(_454, CB1_116x, mad(_460, CB1_114x, (_461 * CB1_115x))) + CB1_117x) / _544))));
              float _601 = asfloat(select(_587, asint(mad((-0.0f - (_583.y + -0.49999237060546875f)), 4.008016109466553f, _461)), asint(((mad(_454, CB1_116y, mad(_460, CB1_114y, (_461 * CB1_115y))) + CB1_117y) / _544))));
              int _636 = min(int((CB1_124x + CB1_125x) + -1.0f), max(int(CB1_124x), int(mad(mad(_599, CB1_123x, CB1_123w), CB1_126x, 0.5f))));
              int _637 = min(int((CB1_124y + CB1_125y) + -1.0f), max(int(CB1_124y), int(mad(mad(_601, CB1_123y, CB1_123z), CB1_126y, 0.5f))));
              // t7 is last frame's TAA output, which the game reads at render resolution in the corner of an output-sized
              // target. With Luma's SR it holds the upscaled image over the whole target: read it at output resolution.
              int2 historyPx = int2(_636, _637);
              const int2 sceneMin = int2(CB1_124x, CB1_124y);
              const int2 sceneMax = int2(CB1_124x + CB1_125x - 1.0f, CB1_124y + CB1_125y - 1.0f);
              int2 historyMin = sceneMin, historyMax = sceneMax;
              float historyScale = 1.0f;
              if (LumaSettings.SRType != 0xFFFFFFFFu)
              {
                const float2 outSize = LumaData.GameData.OutputResolution.xy;
                historyPx = clamp(int2(float2(mad(_599, 0.5f, 0.5f), mad(_601, -0.5f, 0.5f)) * outSize), int2(0, 0), int2(outSize) - 1);
                historyMin = int2(0, 0);
                historyMax = int2(outSize) - 1;
                historyScale = outSize.x / max(CB1_125x, 1.0f);
              }
              const float historyBlend = saturate(_516 * rsqrt(max(dot(float3(_506, _507, _508), float3(_506, _507, _508)), 1e-8f)));
              // Convert from previous frame's PreExposure (1 / PrevPreExposure = CB0_020y) to current PreExposure (CB1_128x)
              // so cone filtering and highlight soft-clamping operate in exposed scene-linear units (1.0 = diffuse white).
              const float exposureScale = CB0_020y * CB1_128x;
#if SSR_CONE
              // Glossy footprint: a GGX lobe of width alpha (= roughness^2, _146) seen from the hit distance covers about
              // distance * alpha pixels. The game point-samples the hit, so a thin bright source (a tube light, a lit
              // edge) reflected in a glossy surface flickers with every jitter of its own image. A 3x3 tent over the
              // footprint (in each source's own pixels) is what the glossy reflection should show anyway.
              float coneR = clamp(length(float2(_460 - _84, _461 - _85) * 0.5f * float2(CB1_122x, CB1_122y)) * _146 * SSR_CONE_SCALE,
                0.0f, SSR_CONE_MAX_PX);
              if (isHair)
                coneR = SSR_CONE_MAX_PX;
              const int2 viewMin = int2(CB1_121x, CB1_121y);
              const int2 viewMax = viewMin + int2(CB1_122x, CB1_122y) - 1;
              const int2 hitPx = viewMin + int2(float2(_460 * 0.5f + 0.5f, 0.5f - _461 * 0.5f) * float2(CB1_122x, CB1_122y));
              float3 reflection = 0.0f;
              float weightSum = 0.0f;
              [unroll]
              for (int cy = -1; cy <= 1; ++cy)
              {
                [unroll]
                for (int cx = -1; cx <= 1; ++cx)
                {
                  const float w = (cx == 0 ? 0.5f : 0.25f) * (cy == 0 ? 0.5f : 0.25f);
                  const float2 o = float2(cx, cy) * coneR;
                  // Depth belongs to the current view, while both colour sources are reprojected.
                  const int2 tapPx = clamp(hitPx + int2(round(o)), viewMin, viewMax);
                  const float tapZ = SsrLinearDepth(T4.Load(int3(tapPx, 0)).x);
                  if ((cx != 0 || cy != 0) && tapZ < _478 - max(2.0f, 0.02f * _478))
                    continue;
                  const float3 history = T7.Load(int3(clamp(historyPx + int2(round(o * historyScale)), historyMin, historyMax), 0)).rgb;
                  const float3 scene = T8.Load(int3(clamp(int2(_636, _637) + int2(round(o)), sceneMin, sceneMax), 0)).rgb;
                  float3 sampleColor = lerp(min(scene, 65504.0f), min(history, 65504.0f), historyBlend) * exposureScale;
                  // Soft-clamp each tap's luminance in exposed units (knee 16, ceiling 32) before averaging so 1000x
                  // emissives don't flicker in the tent without crushing bright light reflections against dark neighbors.
                  const float tapLuma = SsrLuma(sampleColor);
                  const float tapExcess = max(tapLuma - 16.0f, 0.0f);
                  sampleColor *= min(1.0f, (16.0f + 16.0f * tapExcess / (16.0f + tapExcess)) / max(tapLuma, 1e-5f));
                  reflection += w * sampleColor;
                  weightSum += w;
                }
              }
              reflection /= max(weightSum, 1e-8f);
#else
               _638 = T7.Load(int3(historyPx, 0));
               _645 = T8.Load(int3(_636, _637, 0));
              float3 reflection = lerp(min(_645.rgb, 65504.0f), min(_638.rgb, 65504.0f), historyBlend) * exposureScale;
              const float luma = SsrLuma(reflection);
              const float excess = max(luma - 16.0f, 0.0f);
              reflection *= min(1.0f, (16.0f + 16.0f * excess / (16.0f + excess)) / max(luma, 1e-5f));
#endif

              // Fade over the last 8% of the reprojected viewport and near retroreflection.
              const float2 edge = saturate((1.0f - abs(float2(_599, _601))) / 0.16f);
              const float2 vignette = edge * edge * edge * (edge * (edge * 6.0f - 15.0f) + 10.0f);
              const float toCamera = dot(float3(_192, _193, _194), float3(_128, _129, _130));
              const float visibility = vignette.x * vignette.y * (1.0f - smoothstep(0.75f, 0.98f, toCamera));
              float _698 = _146 * _516;
              float _702 = min((1.0f / max((_698 * _698), 9.999999747378752e-06f)), 1.0f);
              float _717 = asfloat(select((((uint)(uint(mad(_28.w, 3.0f, 0.5f))) & 2) != 0), CB0_019y, CB0_019z)) * CB0_019x;
              SV_Target = float4(reflection, 1.0f) * (_717 * _702 * visibility * _451);
              if (isHair)
                SV_Target *= SSR_HAIR_WEIGHT;  // premultiplied: the captures fill the rest
            } else {
              SV_Target.x = 0.0f;
              SV_Target.y = 0.0f;
              SV_Target.z = 0.0f;
              SV_Target.w = 0.0f;
            }
          }
        }
#if SSR_TRACER == 0
        break;
#endif
      }
    }
  } else {
    SV_Target.x = 0.0f;
    SV_Target.y = 0.0f;
    SV_Target.z = 0.0f;
    SV_Target.w = 0.0f;
  }
  return SV_Target;
}
