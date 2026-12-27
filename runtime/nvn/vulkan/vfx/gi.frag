// vfx_gi: one cosine-weighted ray per (half-res) pixel through the depth; the hit's lit colour is the bounce light, accumulated over frames
// (history in texA, reprojected). Ported from the sister project's rtfx/gi.frag. out: rgb = bounce, a = view depth (the history's disocclusion key).
void main() {
    ivec2 ap = ivec2(gl_FragCoord.xy);
    ivec2 ip = ivec2((vec2(ap) + 0.5) * u.a.xy / u.a.zw);
    bool sky;
    vec3 P = eyePx(ip, sky);
    if (sky) { o = vec4(0.0); return; }
    vec3 N; float pxw;
    vec3 cur = vec3(0.0);
    float wkey = linW(P);
    if (normalAt(ip, P, N, pxw)) {
        float fr = float(u.f.y & 255u);
        vec2 r2 = vec2(ign(vec2(ap), fr), ign(vec2(ap) + vec2(17.3, 3.1), fr));
        vec3 D = tangentBasisDir(N, r2);
        vec3 Po = P + N * (0.03 * u.d.w + 0.002 * length(P));
        vec3 h = march(Po, D, u.c.z, int(u.f.z), ign(vec2(ap) + 9.7, fr), u.c.w, false);
        if (h.z >= 0.0) {
            vec3 col = textureLod(colorTex, h.xy, 0.0).rgb;
            float fade = 1.0 - smoothstep(0.6 * u.c.z, u.c.z, h.z);
            vec2 e2 = abs(h.xy * 2.0 - 1.0);
            fade *= 1.0 - smoothstep(0.85, 1.0, max(e2.x, e2.y));
            cur = min(col, vec3(8.0)) * fade;
        }
    }
    vec3 outc = cur;
    if ((u.f.w & 256u) != 0u) {
        vec3 pp = projectPrev(P);
        if (pp.z > 0.0 && all(greaterThan(pp.xy, vec2(0.0))) && all(lessThan(pp.xy, vec2(1.0)))) {
            vec4 hs = textureLod(texA, pp.xy, 0.0);
            if (abs(hs.a - pp.z) < 0.04 * pp.z + 0.05 * u.d.w) outc = mix(min(hs.rgb, vec3(8.0)), cur, 0.12);
        }
    }
    o = vec4(outc, wkey);
}
