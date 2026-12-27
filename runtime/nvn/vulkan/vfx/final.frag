// vfx_final: the last pass over the scene colour: contrast-adaptive sharpening (after Lou Kramer's / AMD FidelityFX CAS, MIT, ported from the sister project's
// shader pack) then a colour grade (style in u.h.z: 1 clarity, 2 vivid, 3 warm; or the strip LUT in texB when u.h.z == 9: N*N x N, red fastest,
// the .cube layout) mixed in by u.g.y. The colour is already gamma-encoded, so both work on it as it is.
vec3 cas(ivec2 ip, vec3 e, float amt) {
    ivec2 rs = ivec2(u.a.xy);
    vec3 a = texelFetch(colorTex, clamp(ip + ivec2(0, -1), ivec2(0), rs - 1), 0).rgb;
    vec3 b = texelFetch(colorTex, clamp(ip + ivec2(-1, 0), ivec2(0), rs - 1), 0).rgb;
    vec3 c = texelFetch(colorTex, clamp(ip + ivec2(1, 0), ivec2(0), rs - 1), 0).rgb;
    vec3 d = texelFetch(colorTex, clamp(ip + ivec2(0, 1), ivec2(0), rs - 1), 0).rgb;
    vec3 mn = min(min(min(a, b), min(c, d)), e), mx = max(max(max(a, b), max(c, d)), e);
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
    float peak = -1.0 / mix(8.0, 5.0, clamp(amt, 0.0, 1.0));
    vec3 wgt = amp * peak;
    vec3 rw = 1.0 / (1.0 + 4.0 * wgt);
    return clamp((e + (a + b + c + d) * wgt) * rw, 0.0, 1.0);
}
vec3 lutSample(vec3 c) {   // strip LUT: slices along x, manual trilinear
    float n = u.g.z;
    vec3 s = clamp(c, 0.0, 1.0) * (n - 1.0);
    float b0 = floor(s.b), b1 = min(b0 + 1.0, n - 1.0), fb = s.b - b0;
    vec2 xy = s.rg + 0.5;
    vec3 c0 = textureLod(texB, vec2((b0 * n + xy.x) / (n * n), xy.y / n), 0.0).rgb;
    vec3 c1 = textureLod(texB, vec2((b1 * n + xy.x) / (n * n), xy.y / n), 0.0).rgb;
    return mix(c0, c1, fb);
}
void main() {
    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec4 col = texelFetch(colorTex, ip, 0);
    vec3 e = col.rgb;
    if (u.g.x > 0.0) e = cas(ip, e, u.g.x);
    if (u.g.y > 0.0) {
        vec3 g = e;
        float luma = dot(e, vec3(0.299, 0.587, 0.114));
        if (u.h.z == 1u) {          // clarity: local contrast (a wide blur's difference), a gentle S curve, a touch of saturation
            vec3 bl = vec3(0.0); float ws = 0.0;
            for (int i = -2; i <= 2; i++) for (int j = -2; j <= 2; j++) {
                vec3 s = texelFetch(colorTex, clamp(ip + ivec2(i, j) * 3, ivec2(0), ivec2(u.a.xy) - 1), 0).rgb;
                bl += s; ws += 1.0;
            }
            bl /= ws;
            g = e + (e - bl) * u.k.x;
            g = mix(g, g * g * (3.0 - 2.0 * g), u.k.y);
            float l2 = dot(g, vec3(0.299, 0.587, 0.114));
            float mxc = max(g.r, max(g.g, g.b)), mnc = min(g.r, min(g.g, g.b));
            g = mix(vec3(l2), g, u.k.z + 0.12 * (1.0 - (mxc - mnc)));              // vibrance: the pale colours take more saturation than the strong ones
            g += (vec3(-0.010, -0.002, 0.010) * (1.0 - l2) + vec3(0.012, 0.006, -0.012) * l2) * u.n.w;   // cool shadows, warm lights (a touch)
            if (u.k.w > 0.0) {
                vec2 q = (vec2(ip) + 0.5) / u.a.xy - 0.5;
                q.x *= u.a.x / u.a.y;
                g *= 1.0 - u.k.w * smoothstep(0.35, 0.95, length(q));
            }
        } else if (u.h.z == 2u) {   // vivid: saturation by vibrance (low-saturation colours more), contrast
            float mx = max(e.r, max(e.g, e.b)), mn = min(e.r, min(e.g, e.b));
            float sat = mx - mn;
            g = mix(vec3(luma), e, 1.0 + 0.45 * (1.0 - sat));
            g = mix(g, g * g * (3.0 - 2.0 * g), 0.22);
        } else if (u.h.z == 3u) {   // warm: a gentle golden-hour tilt
            g = e * vec3(1.05, 1.0, 0.92);
            g = mix(g, g * g * (3.0 - 2.0 * g), 0.15);
        } else if (u.h.z == 9u) g = lutSample(e);
        g = clamp(g + (ign(gl_FragCoord.xy, 0.0) - 0.5) * (1.0 / 255.0), 0.0, 1.0);
        e = mix(e, g, clamp(u.g.y, 0.0, 1.0));
    }
    o = vec4(e, col.a);
}
