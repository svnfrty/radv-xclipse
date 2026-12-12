#version 450
// Exposure from the luminance pass, bloom, ACES fit, then colour grading through a 16^3
// R32G32B32A32_SFLOAT 3D LUT sampled linear, as Bloodborne does (Xclipse samples that format
// nearest: radv-xclipse filters it in the shader, debug.radv_xclipse_filter3d).
layout(set = 0, binding = 0) uniform sampler2D hdr;
layout(set = 0, binding = 1) uniform sampler2D bloom;
layout(set = 0, binding = 2) uniform sampler3D lut;
layout(set = 0, binding = 3, std430) readonly buffer Lum { uint sum; uint count; } lum;
layout(push_constant) uniform PC { vec2 inv_size; vec2 pad; } pc;
layout(location = 0) out vec4 o;
// GB_POST_SKIP: 1 = no LUT sample, 2 = no HDR read, 4 = no bloom read (timing experiments).
layout(constant_id = 0) const int SKIP = 0;
void main() {
   vec2 uv = gl_FragCoord.xy * pc.inv_size;
   vec3 c = ((SKIP & 2) != 0 ? vec3(uv, 0.5) : texture(hdr, uv).rgb) +
            ((SKIP & 4) != 0 ? vec3(0.1) : texture(bloom, uv).rgb) * 0.3;
   float avg = exp2(float(lum.sum) / 16.0 / max(float(lum.count), 1.0) - 20.0);
   c *= 0.18 / max(avg, 1e-3);
   c = clamp((c * (2.51 * c + 0.03)) / (c * (2.43 * c + 0.59) + 0.14), 0.0, 1.0);
   vec3 g = (SKIP & 1) != 0 ? c : texture(lut, c * (15.0 / 16.0) + 0.5 / 16.0).rgb;
   o = vec4(g * (1.0 - dot(uv - 0.5, uv - 0.5) * 0.8), 1.0);
}
