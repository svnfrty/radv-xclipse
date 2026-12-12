#version 450
// Per-object transform from a dynamic uniform buffer (one 256-byte slot per draw), as DXVK and
// shadPS4 bind it; material data in push constants.
layout(location = 0) in vec3 pos;
layout(location = 1) in vec3 nrm;
layout(location = 2) in vec2 uv;
layout(set = 0, binding = 0) uniform Obj { mat4 mvp; mat4 world; vec4 color; } obj;
layout(location = 0) out vec3 v_n;
layout(location = 1) out vec2 v_uv;
layout(location = 2) out vec3 v_wpos;
void main() {
   vec4 w = obj.world * vec4(pos, 1.0);
   v_wpos = w.xyz;
   v_n = mat3(obj.world) * nrm;
   v_uv = uv;
   gl_Position = obj.mvp * vec4(pos, 1.0);
}
