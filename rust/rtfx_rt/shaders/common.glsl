// shared by the three compute shaders of rtfx_rt (prepended by build_shaders.sh)
layout(push_constant) uniform P {
    vec4 c2w[4];   // camera-relative clip -> world, columns
    vec4 a;        // render w, render h, out w, out h
    vec4 sun;      // sun direction (towards the sun, camera-relative world = world), angular radius (rad)
    vec4 g;        // grid cell (px), mesh verts x, mesh verts y, bias scale
    uvec4 f;       // flags (1 clip y up, 2 depth -1..1, 4 reversed Z), frame, 0, 0
} pc;
bool isSky(float d) { return ((pc.f.x & 4u) != 0u ? 1.0 - d : d) > 0.99999; }
vec2 ndcOf(vec2 uv) { return (pc.f.x & 1u) != 0u ? vec2(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y) : 2.0 * uv - 1.0; }
vec3 worldAt(vec2 uv, float d) {
    float zc = (pc.f.x & 2u) != 0u ? 2.0 * d - 1.0 : d;
    vec2 n = ndcOf(uv);
    vec4 w = pc.c2w[0] * n.x + pc.c2w[1] * n.y + pc.c2w[2] * zc + pc.c2w[3];
    return w.xyz / w.w;
}
