Texture2D<float4> Scene : register(t0);
Texture2D<float4> Real : register(t1);
Texture2D<float> Held : register(t2);
Texture2D<float4> Ui : register(t3);
Texture2D<float4> Newer : register(t4);
RWTexture2D<float4> OutScene : register(u0);
RWTexture2D<float4> OutUi : register(u1);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) { row_major float4x4 to_newer; uint2 size; float far_z; uint flags; };
bool Inside(int2 p) { return all(p >= 0) && all(p < int2(size)); }
static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
bool HeldNear(int2 p, int r) {
  if (Held[p] >= 0.5) return true;
  [unroll] for (int i = 0; i < 8; ++i) {
    const int2 a = p + kDirs[i] * r, b = p + kDirs[i] * (r / 2);
    if ((Inside(a) && Held[a] >= 0.5) || (Inside(b) && Held[b] >= 0.5)) return true;
  }
  return false;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const int2 p = int2(id.xy);
  const float4 ui = (flags & 2) != 0 ? Ui[p] : float4(0, 0, 0, 0);
  const bool held = Held[p] >= 0.5;
  if (!held && !HeldNear(p, 24)) {
    OutScene[p] = Scene[p];
    OutUi[p] = ui;
    return;
  }
  OutUi[p] = !held ? ui : (ui.a > 0.5 ? ui : float4(Real[p].rgb, 1));
  if ((flags & 1) != 0) {
    const float2 uv = (float2(p) + 0.5) / float2(size);
    const float4 c = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, far_z, 1), to_newer);
    if (c.w > 0) {
      const float2 n = c.xy / c.w;
      const float2 nuv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
      const int2 q = int2(nuv * float2(size));
      if (all(nuv >= 0) && all(nuv <= 1) && Inside(q) && !HeldNear(q, 64)) {
        OutScene[p] = float4(Newer.SampleLevel(Linear, nuv, 0).rgb, 1);
        return;
      }
    }
  }
  float3 sum = 0;
  float found = 0;
  [unroll] for (int i = 0; i < 8; ++i) {
    [loop] for (int step = 16; step <= 512; step *= 2) {
      const int2 q = p + kDirs[i] * step;
      if (!Inside(q)) break;
      if (!HeldNear(q, 24)) {
        sum += Scene[q].rgb;
        found += 1;
        break;
      }
    }
  }
  OutScene[p] = found > 0 ? float4(sum / found, 1) : Scene[p];
}
