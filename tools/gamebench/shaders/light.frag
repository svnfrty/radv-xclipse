#version 450
// Deferred lighting, drawn as one fullscreen triangle per 128x128 scissor tile (the pattern
// Bloodborne's tiled lighting uses): each tile shades `count` of the 64 lights from `first`.
layout(set = 0, binding = 0) uniform sampler2D g_albedo;
layout(set = 0, binding = 1) uniform sampler2D g_normal;
layout(set = 0, binding = 2) uniform sampler2D g_material;
layout(set = 0, binding = 3) uniform sampler2D g_motion;
layout(set = 0, binding = 4) uniform sampler2D g_depth;
layout(set = 0, binding = 5) uniform Lights { mat4 inv_vp; vec4 cam; vec4 pos_rad[64]; vec4 col[64]; } L;
layout(push_constant) uniform PC { uint first; uint count; vec2 inv_size; } pc;
layout(location = 0) out vec4 o;
void main() {
   ivec2 p = ivec2(gl_FragCoord.xy);
   vec4 a = texelFetch(g_albedo, p, 0);
   vec3 n = texelFetch(g_normal, p, 0).xyz * 2.0 - 1.0;
   vec4 m = texelFetch(g_material, p, 0);
   vec2 mv = texelFetch(g_motion, p, 0).xy;
   float z = texelFetch(g_depth, p, 0).r;
   vec4 wp = L.inv_vp * vec4(gl_FragCoord.xy * pc.inv_size * 2.0 - 1.0, z, 1.0);
   wp /= wp.w;
   vec3 V = normalize(L.cam.xyz - wp.xyz);
   vec3 acc = a.rgb * 0.03;
   for (uint i = 0u; i < pc.count; i++) {
      uint li = (pc.first + i) & 63u;
      vec3 d = L.pos_rad[li].xyz - wp.xyz;
      float dist = length(d);
      vec3 Ld = d / max(dist, 1e-4);
      float att = clamp(1.0 - dist / L.pos_rad[li].w, 0.0, 1.0);
      att *= att;
      vec3 H = normalize(Ld + V);
      float spec = pow(max(dot(n, H), 0.0), mix(8.0, 64.0, m.r));
      acc += (a.rgb * max(dot(n, Ld), 0.0) + spec * m.g) * L.col[li].rgb * att;
   }
   o = vec4(acc * (1.0 + length(mv) * 0.01), 1.0);
}
