Texture2D<float4> Scene : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float> Held : register(t2);
Texture2D<float4> OldColour : register(t3);
Texture2D<float> OldDepth : register(t4);
RWTexture2D<float4> NewColour : register(u0);
RWTexture2D<float> NewDepth : register(u1);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) { uint2 size; uint2 depth_size; uint keep; uint3 pad; row_major float4x4 to_prev; };
bool HeldNear(int2 p) {
  static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
  if (Held[p] >= 0.5) return true;
  [unroll] for (int i = 0; i < 8; ++i)
    [unroll] for (int r = 3; r <= 6; r += 3) {
      const int2 q = clamp(p + kDirs[i] * r, int2(0, 0), int2(size) - 1);
      if (Held[q] >= 0.5) return true;
    }
  return false;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  if (!HeldNear(int2(id.xy))) {
    const int2 q = clamp(int2((float2(id.xy) + 0.5) * float2(depth_size) / float2(size)), int2(0, 0), int2(depth_size) - 1);
    NewColour[id.xy] = float4(Scene[id.xy].rgb, 1);
    NewDepth[id.xy] = Depth[q];
    return;
  }
  NewColour[id.xy] = float4(0, 0, 0, 0);
  NewDepth[id.xy] = -1;
  if (keep == 0) return;
  const float2 uv = (float2(id.xy) + 0.5) / float2(size);
  float d = OldDepth[id.xy];
  float2 p = uv;
  [unroll] for (int i = 0; i < 3; ++i) {
    if (!(d >= 0)) return;
    const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), to_prev);
    if (!(prev.w > 1e-6)) return;
    p = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5);
    if (any(p < 0) || any(p > 1)) return;
    d = OldDepth[clamp(int2(p * float2(size)), int2(0, 0), int2(size) - 1)];
  }
  if (!(d >= 0)) return;
  const float4 c = OldColour.SampleLevel(Linear, p, 0);
  if (c.a < 0.75) return;
  NewColour[id.xy] = float4(c.rgb / c.a, 1);
  NewDepth[id.xy] = d;
}
