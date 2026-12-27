// vfx_apply: the scene colour + contact shadows along the sun + the GI bounce + the reflection (traces sampled depth-aware from their half-size
// images). Ported from the sister project's rtfx/apply.frag. texA = GI trace, texB = reflection trace, texC = ray-traced shadow (1 = lit).
vec4 upsample(sampler2D t, vec2 uv, float w0) {
    vec2 tp = uv * u.a.zw - 0.5;
    ivec2 i0 = ivec2(floor(tp));
    vec2 fr = tp - vec2(i0);
    vec4 acc = vec4(0.0); float ws = 0.0;
    for (int k = 0; k < 4; k++) {
        ivec2 o2 = ivec2(k & 1, k >> 1);
        ivec2 ti = clamp(i0 + o2, ivec2(0), ivec2(u.a.zw) - 1);
        vec2 tu = (vec2(ti) + 0.5) / u.a.zw;
        float d = texelFetch(depthTex, ivec2(tu * u.a.xy), 0).r;
        float w1 = isSky(d) ? 1e9 : linW(eyeAt(tu, d));
        float wb = (o2.x == 1 ? fr.x : 1.0 - fr.x) * (o2.y == 1 ? fr.y : 1.0 - fr.y);
        float wd = 1.0 / (1.0 + 40.0 * abs(w1 - w0) / max(w0, 0.1 * u.d.w));
        float ww = wb * wd + 1e-4;
        acc += texelFetch(t, ti, 0) * ww; ws += ww;
    }
    return acc / ws;
}
void main() {
    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec2 uv = (vec2(ip) + 0.5) / u.a.xy;
    vec4 col = texelFetch(colorTex, ip, 0);
    float d = texelFetch(depthTex, ip, 0).r;
    if (isSky(d)) { o = col; return; }
    vec3 P = eyeAt(uv, d);
    float w0 = linW(P);
    float U = u.d.w;
    vec3 rgb = col.rgb;
    float dbgv = 0.0;
    if (u.b.w > 0.0) {   // contact shadow: a short march towards the sun
        vec3 N; float pxw;
        if (normalAt(ip, P, N, pxw)) {
            vec3 L = normalize(u.b.xyz);
            float nl = dot(N, L);
            if (nl > 0.05) {
                float jit = ign(gl_FragCoord.xy, float(u.f.y & 255u));
                vec3 Po = P + N * (0.015 * U + 0.0015 * length(P));
                float sh;
                if ((u.f.w & 512u) != 0u) {   // ray-query shadow: a 3x3 blur of the half-res trace hides the stair steps of the depth mesh
                    float acc = 0.0;
                    for (int j = -1; j <= 1; j++) for (int i = -1; i <= 1; i++) acc += upsample(texC, uv + vec2(i, j) * 2.0 / u.a.xy, w0).r * (i == 0 && j == 0 ? 2.0 : 1.0);
                    sh = 1.0 - acc / 10.0;
                } else {
                    float len = u.p.x * U;
                    vec3 h = march(Po, L, len, 14, jit, u.c.w * 0.5, false);
                    sh = h.z >= 0.0 ? (1.0 - smoothstep(0.55 * len, len, h.z)) : 0.0;
                }
                float lum = dot(rgb, vec3(0.299, 0.587, 0.114));
                float lit = smoothstep(0.10, 0.45, lum);   // (already dark pixels - the game's own blob shadows, night, interiors - take little)
                float dist = 1.0 - smoothstep(25.0 * U, 70.0 * U, length(P));
                float k = sh * u.b.w * lit * dist * smoothstep(0.05, 0.3, nl);
                rgb *= mix(vec3(1.0), vec3(0.45, 0.52, 0.78), clamp(u.p.y * k * 1.6, 0.0, 1.0));   // tinted blue-violet: the painted look has no black shadows
                dbgv = k;
            }
        }
    }
    if (u.c.x > 0.0) {
        vec4 gi = upsample(texA, uv, w0);
        float lum = dot(col.rgb, vec3(0.299, 0.587, 0.114));
        vec3 alb = col.rgb / (0.15 + lum);
        rgb += alb * gi.rgb * u.c.x;
    }
    if (u.c.y > 0.0) {
        vec4 rf = upsample(texB, uv, w0);
        vec3 rc = rf.rgb / max(rf.a, 1e-3);
        rgb = mix(rgb, rc, clamp(rf.a * u.c.y, 0.0, 0.85));
    }
    uint dbg = u.f.w & 255u;
    if (dbg == 1u) rgb = vec3(dbgv);
    else if (dbg == 2u) rgb = upsample(texA, uv, w0).rgb;
    else if (dbg == 3u) { vec4 rf = upsample(texB, uv, w0); rgb = vec3(rf.a); }
    else if (dbg == 4u) rgb = vec3(fract(w0 / (2.0 * U)));                           // linear distance, a band every 2 m
    else if (dbg == 5u) { vec3 N; float pxw; rgb = normalAt(ip, P, N, pxw) ? 0.5 + 0.5 * N : vec3(0.0); }
    else if (dbg == 6u) { vec3 N; float pxw; rgb = normalAt(ip, P, N, pxw) ? vec3(smoothstep(0.9, 0.999, dot(N, u.d.xyz))) : vec3(0.0); }   // up-facing
    o = vec4(rgb, col.a);
}
