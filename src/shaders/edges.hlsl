Texture2D<float4> Source : register(t0);
Texture2D<float4> Newer : register(t1);
Texture2D<float4> Ui : register(t2);
Texture2D<float4> Older : register(t3);
Texture2D<float> Depth : register(t4);
Texture2D<float> NewerDepth : register(t5);
Texture2D<float> OlderDepth : register(t6);
Texture2D<float> Held : register(t7);
Texture2D<float4> BgColour : register(t8);
Texture2D<float> BgDepth : register(t9);
RWTexture2D<float4> Out : register(u0);
SamplerState Linear : register(s0);
cbuffer Params : register(b0) {
  row_major float4x4 to_drawn;
  row_major float4x4 to_newer;
  row_major float4x4 to_older;
  uint2 size;
  uint2 depth_size;
  float far_z;
  uint flags;
  float hold;  // HoldNearCm in metres: what is nearer stays in place, 0 none
  float4 lin;  // the projection's [10], [11], [14], [15]: a depth's distance
};
float2 Uv(float4x4 m, float4 c, out bool inside, out float z) {
  const float4 p = mul(c, m);
  const float3 n = p.xyz / p.w;
  const float2 uv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
  const float2 margin = 0.5 / float2(size);
  inside = p.w > 0 && all(uv >= margin) && all(uv <= 1 - margin);
  z = n.z;
  return uv;
}
float DepthAt(Texture2D<float> t, float2 uv) {
  const int2 q = clamp(int2(uv * float2(depth_size)), int2(0, 0), int2(depth_size) - 1);
  return t.Load(int3(q, 0));
}
float Dist(float d) { return min(abs((lin.z - d * lin.w) / (d * lin.y - lin.x)), 1e6); }
bool Same(float a, float b) {
  const float da = Dist(a), db = Dist(b);
  return abs(da - db) <= 0.04 * max(da, db);
}
void Put(uint2 at, float3 c, float3 tint) {
  Out[at] = float4((flags & 64) != 0 ? lerp(c, tint, 0.6) : c, 1);
}
int2 Texel(float2 uv) { return clamp(int2(uv * float2(size)), int2(0, 0), int2(size) - 1); }
bool Background(uint2 at, float2 ndc) {
  const float4x4 to_bg = (flags & 256) != 0 ? to_newer : to_drawn;
  bool inside, shown;
  float z;
  if (hold > 0) {
    float own = DepthAt(Depth, Uv(to_drawn, float4(ndc, far_z, 1), shown, z));
    [unroll] for (int i = 0; i < 3; ++i) own = DepthAt(Depth, Uv(to_drawn, float4(ndc, own, 1), shown, z));
    if (Dist(own) < 1.5 * hold) return false;
  }
  float2 b = Uv(to_bg, float4(ndc, far_z, 1), inside, z);
  float d = BgDepth[Texel(b)];
  [unroll] for (int i = 0; i < 3; ++i) {
    if (!(d >= 0) || !inside) return false;
    b = Uv(to_bg, float4(ndc, d, 1), inside, z);
    d = BgDepth[Texel(b)];
  }
  if (!(d >= 0) || !inside) return false;
  const float2 drawn = Uv(to_drawn, float4(ndc, d, 1), shown, z);
  if (!shown || Held[Texel(drawn)] < 0.5) return false;
  Put(at, BgColour[Texel(b)].rgb, float3(1, 1, 0));
  return true;
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  if ((flags & 2) != 0 && Ui[id.xy].a > 0.5) return;
  const float2 uv = (float2(id.xy) + 0.5) / float2(size);
  const float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
  bool inside, shown;
  float z;
  const float2 drawn = Uv(to_drawn, float4(ndc, far_z, 1), inside, z);
  if (!inside) {
    if ((flags & 1) != 0) {
      const float2 p = Uv(to_newer, float4(ndc, far_z, 1), shown, z);
      if (shown) {
        Put(id.xy, Newer.SampleLevel(Linear, p, 0).rgb, float3(1, 0.5, 0));
        return;
      }
    }
    if ((flags & 4) != 0) {
      const float2 p = Uv(to_older, float4(ndc, far_z, 1), shown, z);
      if (shown) {
        Put(id.xy, Older.SampleLevel(Linear, p, 0).rgb, float3(1, 0.5, 0));
        return;
      }
    }
    Put(id.xy, Source.SampleLevel(Linear, saturate(drawn), 0).rgb, float3(1, 0.5, 0));
    return;
  }
  if ((flags & 128) != 0 && Held[id.xy] < 0.5 && Background(id.xy, ndc)) return;
  if ((flags & 8) == 0) return;
  float d = DepthAt(Depth, drawn);
  [unroll] for (int i = 0; i < 3; ++i) d = DepthAt(Depth, Uv(to_drawn, float4(ndc, d, 1), shown, z));
  const float d2 = DepthAt(Depth, Uv(to_drawn, float4(ndc, d, 1), shown, z));
  if (Same(d, d2)) return;
  const bool first_far = Dist(d) > Dist(d2);
  const float back = first_far ? d : d2, front = first_far ? d2 : d;
  if (Dist(back) < 1.3 * Dist(front)) return;
  if (hold > 0 && Dist(front) < hold) return;
  if ((flags & 1) != 0) {
    const float2 p = Uv(to_newer, float4(ndc, back, 1), shown, z);
    if (shown && ((flags & 16) == 0 || Same(DepthAt(NewerDepth, p), z))) {
      Put(id.xy, Newer.SampleLevel(Linear, p, 0).rgb, float3(0, 0.3, 1));
      return;
    }
  }
  if ((flags & 4) != 0 && (flags & 32) != 0) {
    const float2 p = Uv(to_older, float4(ndc, back, 1), shown, z);
    if (shown && Same(DepthAt(OlderDepth, p), z)) Put(id.xy, Older.SampleLevel(Linear, p, 0).rgb, float3(0, 1, 1));
  }
}
