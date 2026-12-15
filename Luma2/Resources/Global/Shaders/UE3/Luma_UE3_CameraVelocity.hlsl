// Luma: cs_5_0
// Previous UV minus current UV. A game shader can supply the same rows and rect from LumaData.
#ifndef UE3_VIEW_RECT
cbuffer TemporalView : register(b0)
{
   float4 UE3_REPROJECTION[4];
   float4 UE3_VIEW_RECT;
   float4 ObjectParams; // has objects, includes camera, reserved
}
Texture2D<float> ScreenMotionMask : register(t2);
Texture2D<float2> ObjectVelocity : register(t1);
#define UE3_MERGE_OBJECTS
#endif

Texture2D<float4> SceneDepth : register(t0);
RWTexture2D<float4> Velocity : register(u0);

[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
   float device_depth = min(SceneDepth.Load(int3(id.xy, 0)).x, 1.0);


   // Jittered NDC of the pixel center (the jitter is part of the matrices, like for the objects)
   float4 view_rect = UE3_VIEW_RECT; // Size (xy), origin (zw)
   if (any(float2(id.xy) < view_rect.zw) || any(float2(id.xy) >= view_rect.zw + view_rect.xy))
      return;
   float2 ndc = (float2(id.xy) - view_rect.zw + 0.5) * (float2(2.0, -2.0) / view_rect.xy) + float2(-1.0, 1.0);

   float4x4 reprojection = float4x4(UE3_REPROJECTION[0], UE3_REPROJECTION[1], UE3_REPROJECTION[2], UE3_REPROJECTION[3]);

   float2 source = ndc;
#ifdef UE3_MERGE_OBJECTS
   if (ObjectParams.x != 0.0)
   {
      float2 delta = ObjectVelocity.Load(int3(id.xy, 0));
      // The mirror clears to (8,8). Zero is a valid stationary sample.
      if (all(abs(delta) <= 2.0))
      {
         if ((ObjectParams.y != 0.0 && any(delta != 0.0)) || ScreenMotionMask.Load(int3(id.xy, 0)) > 0.0)
         {
            Velocity[id.xy] = float4(delta * float2(-0.5, 0.5), 0, 0);
            return;
         }
         source -= delta;
      }
   }
#endif
   float4 prev_clip = mul(float4(source, device_depth, 1.0), reprojection);
   float2 prev_ndc = abs(prev_clip.w) > 1e-8 ? prev_clip.xy / prev_clip.w : ndc;
   float2 velocity = (ndc - prev_ndc) * float2(-0.5, 0.5);
   Velocity[id.xy] = float4(velocity, velocity.x, velocity.x);
}
