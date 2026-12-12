#version 450
// dcc_readback: four 1/4-width regions that compress differently under DCC. Every value is k/255,
// exact in RGBA8; tools/xtest/xtest.c dcc_expect() computes the same.
layout(push_constant) uniform PC { vec4 p; } pc; // p.x = image width, p.y = x shift
layout(location = 0) out vec4 o;
uint hash(uint x) {
   x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
   return x;
}
void main() {
   uvec2 q = uvec2(gl_FragCoord.xy) + uvec2(uint(pc.p.y), 0u);
   uint region = (q.x * 4u / uint(pc.p.x)) & 3u;
   uvec4 c;
   if (region == 0u)
      c = uvec4(64u, 128u, 192u, 255u);                                   // constant
   else if (region == 1u)
      c = uvec4(q.x & 255u, q.y & 255u, 128u, 255u);                      // gradient
   else if (region == 2u) {
      uint h = hash(q.y * 4096u + q.x);                                   // noise
      c = uvec4(h & 255u, (h >> 8) & 255u, (h >> 16) & 255u, h >> 24);
   } else
      c = (((q.x >> 2) ^ (q.y >> 2)) & 1u) != 0u ? uvec4(255u, 0u, 0u, 255u) : uvec4(0u, 0u, 255u, 255u);
   o = vec4(c) / 255.0;
}
