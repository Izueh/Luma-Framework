// SR's output (read from its copy in the history, u3) into the resolve's output (u2), in the range the game's TAA guarantees, [0, 65504]

Texture2D<float4> sr_output : register(t0);
RWTexture2D<float4> resolve_output : register(u0);

[numthreads(8, 8, 1)]
void main(uint2 dtid : SV_DispatchThreadID)
{
   uint width, height;
   resolve_output.GetDimensions(width, height);
   if (dtid.x >= width || dtid.y >= height)
      return;
   resolve_output[dtid] = clamp(sr_output.Load(int3(dtid, 0)), 0.0, 65504.0);
}
