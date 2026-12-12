#version 450
// G-buffer fill: albedo (BC7 when the GPU takes it), normal map (BC1), four render targets.
layout(location = 0) in vec3 v_n;
layout(location = 1) in vec2 v_uv;
layout(location = 2) in vec3 v_wpos;
layout(set = 0, binding = 1) uniform sampler2D albedo;
layout(set = 0, binding = 2) uniform sampler2D nmap;
layout(push_constant) uniform PC { vec4 tint; uint material; } pc;
layout(location = 0) out vec4 o_albedo;   // RGBA8
layout(location = 1) out vec4 o_normal;   // A2B10G10R10
layout(location = 2) out vec4 o_material; // RGBA8
layout(location = 3) out vec2 o_motion;   // RG16F
void main() {
   vec4 a = texture(albedo, v_uv);
   vec3 tn = texture(nmap, v_uv * 2.0).xyz * 2.0 - 1.0;
   vec3 n = normalize(v_n + tn * 0.3);
   o_albedo = a * pc.tint;
   o_normal = vec4(n * 0.5 + 0.5, 1.0);
   o_material = vec4(0.5, float(pc.material & 7u) / 7.0, a.a, 1.0);
   o_motion = v_wpos.xy * 0.001;
}
