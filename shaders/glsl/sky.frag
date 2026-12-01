#version 450
#include "include/globals.glsl"
#include "include/sky.glsl"

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

// active environment's source cubemap, or a flat-colour placeholder
layout(set = 0, binding = BIND_SKY) uniform samplerCube t_sky;
layout(set = 1, binding = 0) uniform sampler2D t_noise;

void main() {
    // gbuffer viewport is Y-flipped, so this pixel's NDC.y is 1 - 2 * v_uv.y
    vec4 far_view = g.inv_proj * vec4(v_uv.x * 2.0 - 1.0, 1.0 - v_uv.y * 2.0, 1.0, 1.0);
    vec3 dir      = normalize(mat3(g.inv_view) * (far_view.xyz / far_view.w));
    vec3 sky      = g.misc.z > 0.5 ? procedural_sky(dir, t_noise) : texture(t_sky, dir).rgb * g.misc.y;
    out_color = vec4(sky, 1.0);
}
