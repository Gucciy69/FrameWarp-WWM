Texture2D<float4> Real : register(t0);
Texture2D<float4> Hudless : register(t1);
RWTexture2D<float4> Ui : register(u0);
RWByteAddressBuffer Count : register(u1);
RWTexture2D<float> History : register(u2);
cbuffer Params : register(b0) { uint2 size; float tolerance; uint slot; };
bool Hud(int2 p) {
  const float3 d = abs(Real[p].rgb - Hudless[p].rgb);
  return max(d.r, max(d.g, d.b)) > tolerance;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const bool centre = Hud(int2(id.xy));
  bool hud = centre;
  [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
      hud = hud || Hud(clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(size) - 1));
  if (hud && (id.x & 3) == 0 && (id.y & 3) == 0) Count.InterlockedAdd(slot * 4, 1);
  float a = centre ? 1.0 : (hud ? 0.5 : 0.0);
  a = max(a, History[id.xy] * 0.5);
  if (a < 0.2) a = 0;
  History[id.xy] = a;
  Ui[id.xy] = a > 0 ? float4(Real[id.xy].rgb, a) : float4(0, 0, 0, 0);
}
