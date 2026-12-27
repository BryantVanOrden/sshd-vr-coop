// vfx_quest: the whole headset look in ONE pass per eye (an Adreno pays for every pass: load, store, barriers), rendered straight into the scene layer from
// a copy of it: CAS sharpen, then (optional) half-res ambient occlusion and contact shadows, aerial haze as a distance cue, and a gentle grade.
// Everything is computed from the pixel's own neighbourhood and its eye-space position (u.iproj holds that eye's off-axis projection), nothing is anchored to
// the image's centre or edges (no vignette, no screen-space rays): the two eyes get the same look.
vec3 cas(ivec2 ip, vec3 e, float amt) {
    ivec2 rs = ivec2(u.a.xy);
    vec3 a = texelFetch(colorTex, clamp(ip + ivec2(0, -1), ivec2(0), rs - 1), 0).rgb;
    vec3 b = texelFetch(colorTex, clamp(ip + ivec2(-1, 0), ivec2(0), rs - 1), 0).rgb;
    vec3 c = texelFetch(colorTex, clamp(ip + ivec2(1, 0), ivec2(0), rs - 1), 0).rgb;
    vec3 d = texelFetch(colorTex, clamp(ip + ivec2(0, 1), ivec2(0), rs - 1), 0).rgb;
    vec3 mn = min(min(min(a, b), min(c, d)), e), mx = max(max(max(a, b), max(c, d)), e);
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0));
    vec3 wgt = amp * (-1.0 / mix(8.0, 5.0, clamp(amt, 0.0, 1.0)));
    return clamp((e + (a + b + c + d) * wgt) / (1.0 + 4.0 * wgt), 0.0, 1.0);
}
// the half-res AO image (r visibility, g distance), 2x2 depth-aware upsample
float aoAt(vec2 uv, float dist) {
    vec2 ap = uv * u.a.zw - 0.5;
    ivec2 i0 = ivec2(floor(ap));
    vec2 fr = ap - vec2(i0);
    float sum = 0.0, ws = 0.0, tol = 0.05 * dist + 0.03 * u.d.w;
    for (int k = 0; k < 4; k++) {
        ivec2 o2 = ivec2(k & 1, k >> 1);
        vec2 v = texelFetch(texA, clamp(i0 + o2, ivec2(0), ivec2(u.a.zw) - 1), 0).rg;
        float w = (o2.x == 1 ? fr.x : 1.0 - fr.x) * (o2.y == 1 ? fr.y : 1.0 - fr.y) + 0.05;
        w *= v.g > 0.0 ? exp(-abs(v.g - dist) / tol) + 1e-4 : 1e-4;
        sum += v.r * w; ws += w;
    }
    return sum / ws;
}
void main() {
    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec2 uv = (vec2(ip) + 0.5) / u.a.xy;
    vec4 col = texelFetch(colorTex, ip, 0);
    vec3 rgb = col.rgb;
    if (u.g.x > 0.0) rgb = cas(ip, rgb, u.g.x);
    float d = texelFetch(depthTex, ip, 0).r;
    if (!isSky(d)) {
        vec3 P = eyeAt(uv, d);
        float dist = length(P), U = u.d.w;
        if (u.h.x > 0u) {   // ambient occlusion
            float ao = aoAt(uv, dist);
            float fadeW = 1.0 - smoothstep(u.e.w, u.g.w, dist);
            rgb *= pow(mix(1.0, pow(clamp(ao, 0.0, 1.0), u.e.z), u.e.y * fadeW), 0.45);
        }
        if (u.b.w > 0.0 && dist < 40.0 * U) {   // contact shadow: a short march towards the sun
            vec3 N; float pxw;
            if (normalAt(ip, P, N, pxw)) {
                vec3 L = normalize(u.b.xyz);
                float nl = dot(N, L);
                if (nl > 0.05) {
                    float len = u.p.x * U;
                    vec3 h = march(P + N * (0.015 * U + 0.0015 * dist), L, len, 8, ign(gl_FragCoord.xy, 0.0), u.c.w * 0.5, false);
                    float sh = h.z >= 0.0 ? (1.0 - smoothstep(0.55 * len, len, h.z)) : 0.0;
                    float lit = smoothstep(0.10, 0.45, dot(rgb, vec3(0.299, 0.587, 0.114)));
                    float k = sh * u.b.w * lit * (1.0 - smoothstep(25.0 * U, 40.0 * U, dist)) * smoothstep(0.05, 0.3, nl);
                    rgb *= mix(vec3(1.0), vec3(0.45, 0.52, 0.78), clamp(u.p.y * k * 1.6, 0.0, 1.0));
                }
            }
        }
        if (u.m.w > 0.0) {   // aerial haze: distance fades towards a pale sky blue, warmer towards the sun
            float amt = (1.0 - exp(-max(dist - u.n.x, 0.0) * u.n.y)) * u.m.w;
            float sd = max(dot(P / max(dist, 1e-5), normalize(u.b.xyz)), 0.0);
            vec3 hz = mix(vec3(0.60, 0.74, 0.93), vec3(1.0, 0.87, 0.64), u.n.z * pow(sd, 6.0));
            rgb = mix(rgb, hz, clamp(amt, 0.0, 0.6));
        }
    }
    if (u.g.y > 0.0) {   // grade: vibrance (pale colours take more than strong ones), a gentle S curve, cool shadows / warm lights
        float luma = dot(rgb, vec3(0.299, 0.587, 0.114));
        float chroma = max(rgb.r, max(rgb.g, rgb.b)) - min(rgb.r, min(rgb.g, rgb.b));
        vec3 g = clamp(mix(vec3(luma), rgb, 1.0 + u.k.z * (1.0 - chroma)), 0.0, 1.0);
        g = mix(g, g * g * (3.0 - 2.0 * g), u.k.y);
        float l2 = dot(g, vec3(0.299, 0.587, 0.114));
        g += (vec3(-0.010, -0.002, 0.012) * (1.0 - l2) + vec3(0.014, 0.007, -0.012) * l2) * u.n.w;
        rgb = mix(rgb, clamp(g, 0.0, 1.0), u.g.y);
    }
    o = vec4(rgb, col.a);
}
