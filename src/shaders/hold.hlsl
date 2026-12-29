Texture2D<float> Depth : register(t0);
Texture2D<float> Before : register(t1);
Texture2D<float2> Motion : register(t2);
RWTexture2D<float> Mask : register(u0);
RWByteAddressBuffer Count : register(u1);
RWTexture2D<float> Memory : register(u2);
Texture2D<float4> Now : register(t3);
Texture2D<float4> Was : register(t4);
cbuffer Params : register(b0) {
  uint2 size; uint2 depth_size;
  float a; float b; float c; float limit;
  uint slot; uint grow; uint moving; uint camera_included;
  float2 mv_scale; uint2 mv_size;
  float reach; float min_uv; float decay; uint remember;
  row_major float4x4 to_prev;
};
float DistanceAt(float d) {
  const float den = c * d - a;
  return abs(den) > 1e-12 ? abs(b / den) : 1e30;
}
bool NearAt(float d) { return DistanceAt(d) < limit; }
bool CameraMotion(float2 uv, float d, out float2 cam) {
  const float4 prev = mul(float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1), to_prev);
  cam = float2(0, 0);
  if (!(prev.w > 1e-6)) return false;
  cam = float2(prev.x / prev.w * 0.5 + 0.5, 0.5 - prev.y / prev.w * 0.5) - uv;
  return true;
}
float3 Tone(float3 c) { c = max(c, 0); return c / (1 + c); }
float Differ(float3 x, float3 y) { const float3 d = abs(Tone(x) - Tone(y)); return max(d.r, max(d.g, d.b)); }
bool Inside(float2 uv) { return all(uv >= 0) && all(uv <= 1); }
bool StaysByColour(uint2 at, int2 q) {
  const float2 uv = (float2(at) + 0.5) / float2(size);
  float2 cam;
  if (!CameraMotion(uv, Depth[q], cam) || length(cam) < 1.5 * min_uv || !Inside(uv + cam)) return false;
  const int2 from = int2((uv + cam) * float2(size));
  float still = 0, world = 0;
  [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x) {
      const int2 o = int2(x, y);
      const int2 a = clamp(int2(at) + o, int2(0, 0), int2(size) - 1);
      const float3 now = Now[a].rgb;
      still += Differ(now, Was[a].rgb);
      world += Differ(now, Was[clamp(from + o, int2(0, 0), int2(size) - 1)].rgb);
    }
  return world > 2.0 && still < 0.25 * world;
}
bool BesideNear(int2 q) {
  static const int2 kDirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)};
  const float scale = float(depth_size.x) / float(size.x);
  [unroll] for (int k = 1; k <= 3; ++k) {
    const int step = max(1, int(8.0 * k * scale));
    [unroll] for (int i = 0; i < 8; ++i) {
      const int2 p = clamp(q + kDirs[i] * step, int2(0, 0), int2(depth_size) - 1);
      if (NearAt(Depth[p])) return true;
    }
  }
  return false;
}
bool Moving(int2 p) {
  const float d = Depth[p];
  if (DistanceAt(d) >= reach) return false;
  const float2 uv = (float2(p) + 0.5) / float2(depth_size);
  float2 cam;
  if (!CameraMotion(uv, d, cam)) return false;
  const float moved = length(cam);
  if (!(moved >= min_uv)) return false;
  const int2 m = clamp(int2(uv * float2(mv_size)), int2(0, 0), int2(mv_size) - 1);
  const float2 mv = Motion[m] * mv_scale;
  const float2 total = camera_included != 0 ? mv : mv + cam;
  return length(total) < 0.3 * moved;
}
bool NearDepth(int2 p) { return NearAt(Depth[p]) || NearAt(Before[p]); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  const int2 q = int2((float2(id.xy) + 0.5) * float2(depth_size) / float2(size));
  const int r = 2 + int(grow), s = max(1, (2 * r + 5) / 6), n = (2 * r + s - 1) / s;
  bool near = false, moved = false;
  [loop] for (int i = 0; i <= n && !near && !moved; ++i)
    [loop] for (int j = 0; j <= n && !near && !moved; ++j) {
      const int2 p = clamp(q + int2(min(j * s, 2 * r) - r, min(i * s, 2 * r) - r), int2(0, 0), int2(depth_size) - 1);
      near = NearDepth(p);
      if (!near && (moving & 1) != 0) moved = Moving(p);
    }
  const bool by_colour = !near && !moved && (moving & 2) != 0 && BesideNear(q) && StaysByColour(id.xy, q);
  float kept = 0;
  if (remember != 0) {
    const float was = Memory[id.xy];
    kept = max(moved ? 1.0 : 0.0, (was == was ? was : 0.0) * decay);
    Memory[id.xy] = kept;
  }
  const bool held = near || moved || by_colour || kept >= 0.5;
  if (held && (id.x & 3) == 0 && (id.y & 3) == 0) Count.InterlockedAdd(slot * 4, 1);
  Mask[id.xy] = held ? 1.0 : 0.0;
}
