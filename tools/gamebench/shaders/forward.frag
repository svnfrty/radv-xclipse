#version 450
// Forward shading with a variable ALU cost (ALU lights). SEED only changes a folded constant, so
// every SEED is a different shader binary: the compile scenario uses it to defeat shader caches.
layout(location = 0) in vec3 v_n;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec3 v_wpos;
layout(set = 0, binding = 1) uniform sampler2D tex;
layout(push_constant) uniform PC { vec4 tint; uint material; } pc;
layout(constant_id = 0) const int ALU = 4;
layout(constant_id = 1) const uint SEED = 0u;
layout(location = 0) out vec4 o;
void main() {
   vec4 c = texture(tex, v_uv * (1.0 + float(pc.material & 3u)));
   vec3 n = normalize(v_n);
   vec3 acc = vec3(0.05);
   for (int i = 0; i < ALU; i++) {
      float a = float(i) * 1.7 + float(SEED) * 1e-3;
      vec3 L = normalize(vec3(sin(a), 0.8, cos(a)));
      vec3 h = normalize(L + vec3(0.0, 0.0, 1.0));
      acc += c.rgb * max(dot(n, L), 0.0) * 0.3 + pow(max(dot(n, h), 0.0), 16.0) * 0.1;
   }
   o = vec4(acc * pc.tint.rgb, c.a * pc.tint.a);
}
