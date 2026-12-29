Texture2D<float> Held : register(t0);
Texture2D<float4> Ui : register(t1);
RWTexture2D<float4> Out : register(u0);
cbuffer Params : register(b0) { uint2 size; uint held; uint hud; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  float4 c = Out[id.xy];
  if (held != 0 && Held[id.xy] > 0.5) c.rgb = lerp(c.rgb, float3(0, 1, 0), 0.4);
  if (hud != 0 && Ui[id.xy].a > 0.5) c.rgb = lerp(c.rgb, float3(1, 0, 1), 0.4);
  Out[id.xy] = c;
}
