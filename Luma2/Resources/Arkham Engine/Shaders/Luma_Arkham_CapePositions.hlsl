// Luma: vs_5_0
Buffer<float4> Current : register(t0);
Buffer<float4> Previous : register(t1);

void main(uint vertex : SV_VertexID, out float4 current : TEXCOORD0,
          out float4 previous : TEXCOORD1, out float4 position : SV_Position)
{
   position = current = Current[vertex];
   previous = Previous[vertex];
}
