Texture2D<uint> Bits : register(t0);
RWTexture2D<float> Depth : register(u0);
cbuffer Params : register(b0) { uint2 size; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= size)) return;
  Depth[id.xy] = float(Bits[id.xy] & 0xFFFFFF) / 16777215.0;
}
