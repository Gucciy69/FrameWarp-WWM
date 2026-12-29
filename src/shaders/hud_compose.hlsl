Texture2D<float4> Real : register(t0);
Texture2D<float4> Scene : register(t1);
Texture2D<float4> Ui : register(t2);
RWTexture2D<float4> Out : register(u0);
cbuffer Params : register(b0) { uint2 size; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  Out[id.xy] = Ui[id.xy].a > 0.5 ? float4(Scene[id.xy].rgb, 1) : Real[id.xy];
}
