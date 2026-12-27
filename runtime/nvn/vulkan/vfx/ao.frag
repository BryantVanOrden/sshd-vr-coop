// vfx_ao pass 1: GTAO (horizon based; Jimenez et al. 2016, after Intel's XeGTAO), ported from the sister Breath of the Wild project's postfx/gtao.frag, in eye space.
// Output (AO image, RG16F, render size or half): r = visibility 1 (open) .. 0, g = distance of the pixel from the eye (0 = sky): the blur's key.
const float PI = 3.14159265;
const float HALF_PI = 1.57079633;
void main() {
    ivec2 ap = ivec2(gl_FragCoord.xy);
    vec2 sc = u.a.xy / u.a.zw;
    ivec2 ip = ivec2((vec2(ap) + 0.5) * sc);
    bool sky;
    vec3 P = eyePx(ip, sky);
    if (sky) { o = vec4(1.0, 0.0, 0.0, 1.0); return; }
    float dist = length(P);
    vec3 V = -P / max(dist, 1e-5);
    vec3 N; float pxWorld;
    bool s1, s2, s3, s4;
    vec3 Pl = eyePx(ip + ivec2(-1, 0), s1), Pr = eyePx(ip + ivec2(1, 0), s2);
    vec3 Pu = eyePx(ip + ivec2(0, -1), s3), Pd = eyePx(ip + ivec2(0, 1), s4);
    vec3 dX = length(Pr - P) < length(P - Pl) ? Pr - P : P - Pl;
    vec3 dY = length(Pd - P) < length(P - Pu) ? Pd - P : P - Pu;
    if (s2 && !s1) dX = P - Pl; else if (s1 && !s2) dX = Pr - P;
    if (s4 && !s3) dY = P - Pu; else if (s3 && !s4) dY = Pd - P;
    N = cross(dX, dY);
    float nl = length(N);
    if (nl < 1e-12) { o = vec4(1.0, dist, 0.0, 1.0); return; }
    N /= nl;
    if (dot(N, V) < 0.0) N = -N;
    pxWorld = max(0.5 * (length(dX) + length(dY)), 1e-5);
    float radius = u.e.x;
    float radPx = clamp(radius / pxWorld, 3.0, 0.20 * u.a.x);
    int slices = int(u.h.x), steps = int(u.h.y);
    float noiseA = ign(vec2(ap), 0.0);
    float noiseS = ign(vec2(ap) + vec2(5.588238, 11.3), 0.0);
    float vis = 0.0;
    for (int i = 0; i < slices; i++) {
        float phi = (float(i) + noiseA) * PI / float(slices);
        vec2 dir = vec2(cos(phi), sin(phi));
        vec3 dirW = normalize(dir.x * dX + dir.y * dY);
        vec3 ortho = dirW - dot(dirW, V) * V;
        float ol = length(ortho);
        if (ol < 1e-5) continue;
        ortho /= ol;
        vec3 axis = normalize(cross(ortho, V));
        vec3 projN = N - axis * dot(N, axis);
        float projLen = length(projN);
        if (projLen < 1e-5) { vis += 1.0; continue; }
        float cosN = clamp(dot(projN, V) / projLen, 0.0, 1.0);
        float n = sign(dot(ortho, projN)) * acos(cosN);
        float hc0 = -1.0, hc1 = -1.0;
        for (int j = 0; j < steps; j++) {
            float t = (float(j) + noiseS) / float(steps);
            t = t * t;
            float rpx = max(1.0, t * radPx);
            vec2 off = dir * rpx;
            bool sk0, sk1;
            vec3 S1 = eyePx(ip + ivec2(round(off)), sk1) - P;
            vec3 S0 = eyePx(ip - ivec2(round(off)), sk0) - P;
            float l1 = length(S1), l0 = length(S0);
            float w1 = sk1 ? 0.0 : clamp(1.0 - (l1 * l1) / (radius * radius), 0.0, 1.0);
            float w0 = sk0 ? 0.0 : clamp(1.0 - (l0 * l0) / (radius * radius), 0.0, 1.0);
            float c1 = dot(S1, V) / max(l1, 1e-5), c0 = dot(S0, V) / max(l0, 1e-5);
            hc1 = max(hc1, mix(-1.0, c1, w1));
            hc0 = max(hc0, mix(-1.0, c0, w0));
        }
        float h0 = -acos(clamp(hc0, -1.0, 1.0)), h1 = acos(clamp(hc1, -1.0, 1.0));
        h0 = n + clamp(h0 - n, -HALF_PI, HALF_PI);
        h1 = n + clamp(h1 - n, -HALF_PI, HALF_PI);
        float sn = sin(n);
        float ia0 = (cosN + 2.0 * h0 * sn - cos(2.0 * h0 - n)) * 0.25;
        float ia1 = (cosN + 2.0 * h1 * sn - cos(2.0 * h1 - n)) * 0.25;
        vis += projLen * (ia0 + ia1);
    }
    vis = clamp(vis / float(slices), 0.0, 1.0);
    o = vec4(vis, dist, 0.0, 1.0);
}
