// vfx_refl: mirror ray for surfaces that look like water / polished flat floor (see maskAt), marched in the depth, refined with a binary search.
// Ported from the sister project's rtfx/refl.frag. out: rgb x w = reflected colour, a = confidence x Fresnel x mask (premultiplied, accumulated over frames in texB).
float maskAt(ivec2 ip, vec3 N, vec3 P) {
    float up = smoothstep(0.994, 0.9993, dot(N, u.d.xyz));
    if (up <= 0.0) return 0.0;
    const ivec2 offs[4] = ivec2[4](ivec2(6, 0), ivec2(-6, 0), ivec2(0, 6), ivec2(0, -6));
    float f = up;
    float tol = 0.0035 * length(P) + 0.01 * u.d.w;
    for (int i = 0; i < 4; i++) {
        bool sk;
        vec3 Q = eyePx(ip + offs[i], sk);
        if (sk) return 0.0;
        f = min(f, 1.0 - smoothstep(tol, 3.0 * tol, abs(dot(Q - P, N))));
    }
    return f;
}
void main() {
    ivec2 ap = ivec2(gl_FragCoord.xy);
    ivec2 ip = ivec2((vec2(ap) + 0.5) * u.a.xy / u.a.zw);
    bool sky;
    vec3 P = eyePx(ip, sky);
    if (sky) { o = vec4(0.0); return; }
    vec3 N; float pxw;
    if (!normalAt(ip, P, N, pxw)) { o = vec4(0.0); return; }
    vec3 V = normalize(-P);
    float m = maskAt(ip, N, P);
    if (m <= 0.0) { o = vec4(0.0); return; }
    float nv = clamp(dot(N, V), 0.0, 1.0);
    float F = 0.02 + 0.98 * pow(1.0 - nv, 5.0);
    vec3 R = reflect(-V, N);
    float fr = float(u.f.y & 255u);
    vec3 Po = P + N * (0.02 * u.d.w + 0.002 * length(P));
    vec3 h = march(Po, R, u.c.z * 4.0, int(u.f.z) * 2, ign(vec2(ap), fr), u.c.w, true);
    vec3 col; float conf;
    if (h.z >= 0.0) {
        col = textureLod(colorTex, h.xy, 0.0).rgb;
        vec2 e2 = abs(h.xy * 2.0 - 1.0);
        conf = 1.0 - smoothstep(0.80, 1.0, max(e2.x, e2.y));
    } else {
        vec3 pr = project(Po + R * 200000.0);
        conf = 0.0; col = vec3(0.0);
        if (pr.z > 0.0 && all(greaterThan(pr.xy, vec2(0.0))) && all(lessThan(pr.xy, vec2(1.0)))) {
            float d = texelFetch(depthTex, ivec2(pr.xy * u.a.xy), 0).r;
            if (isSky(d)) {
                vec2 e2 = abs(pr.xy * 2.0 - 1.0);
                conf = 1.0 - smoothstep(0.80, 1.0, max(e2.x, e2.y));
                col = textureLod(colorTex, pr.xy, 0.0).rgb;
            }
        }
    }
    float wgt = conf * F * m;
    vec4 cur = vec4(min(col, vec3(16.0)) * wgt, wgt);
    if ((u.f.w & 256u) != 0u) {
        vec3 pp = projectPrev(P);
        if (pp.z > 0.0 && all(greaterThan(pp.xy, vec2(0.0))) && all(lessThan(pp.xy, vec2(1.0)))) cur = mix(textureLod(texB, pp.xy, 0.0), cur, 0.2);
    }
    o = cur;
}
