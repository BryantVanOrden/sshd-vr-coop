// vfx common header (prepended to every vfx_*.frag by tools/gen_vfx_inc.py). One frame (one eye) at a time.
// Ported from the sister Breath of the Wild project (runtime/nvn/vulkan/rtfx/common.glsl, postfx/*.frag): the world-space maths became EYE-SPACE
// maths (the eye's view space, y up after a rotation by `d.xyz`), because SSHD's camera is two matrices in a constant buffer:
// iproj = inverse of the eye's projection (P * E), proj = P * E. Lengths are game units (about 1 cm); `a.w`-free: U = units per metre.
layout(set = 0, binding = 0) uniform sampler2D depthTex;   // scene depth, nearest, render size
layout(set = 0, binding = 1) uniform sampler2D colorTex;   // scene colour (gamma-encoded bytes as the game wrote them), render size
layout(set = 0, binding = 2) uniform sampler2D texA;       // pass dependent (AO image / GI trace / history)
layout(set = 0, binding = 3) uniform sampler2D texB;       // reflection trace / LUT strip
layout(set = 0, binding = 4) uniform sampler2D texC;       // ray-traced shadow (rtfx_rt), when it ran
layout(std140, set = 0, binding = 5) uniform UB {
    mat4 iproj;    // clip -> eye space
    mat4 proj;     // eye space -> clip
    mat4 pproj;    // eye space (this frame) -> clip of the last frame of the same eye
    vec4 a;        // render w, render h, trace w, trace h
    vec4 b;        // sun direction (towards the sun, eye space), contact shadow strength
    vec4 c;        // gi strength, reflection strength, ray length (units), thickness scale
    vec4 d;        // world up in eye space xyz, units per metre
    vec4 e;        // ao: radius (units), intensity, power, fade start (units)
    vec4 g;        // sharpen amount, grade strength, lut size, ao fade end (units)
    uvec4 f;       // flags (1 row 0 = bottom, 2 depth was -1..1, 4 reversed Z), frame, march steps, debug (low byte) + 256 history valid + 512 rt shadow
    uvec4 h;       // ao slices, ao steps, grade style, unused
    vec4 k;        // grade: clarity amount, curve amount, saturation, vignette
    vec4 m;        // atmosphere: sun uv xy (screen), god-ray strength, haze strength
    vec4 n;        // atmosphere: haze start (units), haze density per unit, haze warm amount, split-tone strength
    vec4 p;        // contact shadow reach (metres), darkness, unused, unused
} u;
layout(location = 0) out vec4 o;

float ign(vec2 p, float fr) { p += 5.588238 * fr; return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }
bool isSky(float d) { return (u.f.x & 4u) != 0u ? d <= 1e-6 : d >= 0.999999; }
vec2 ndcOf(vec2 uv) { return (u.f.x & 1u) != 0u ? vec2(2.0 * uv.x - 1.0, 2.0 * uv.y - 1.0) : vec2(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y); }
vec2 uvOfNdc(vec2 n) { return (u.f.x & 1u) != 0u ? vec2(0.5 * n.x + 0.5, 0.5 * n.y + 0.5) : vec2(0.5 * n.x + 0.5, 0.5 - 0.5 * n.y); }

vec3 eyeAt(vec2 uv, float d) {
    float zc = (u.f.x & 2u) != 0u ? 2.0 * d - 1.0 : d;
    vec2 n = ndcOf(uv);
    vec4 w = u.iproj * vec4(n, zc, 1.0);
    return w.xyz / w.w;
}
vec3 eyePx(ivec2 ip, out bool sky) {
    ivec2 rs = ivec2(u.a.xy);
    ip = clamp(ip, ivec2(0), rs - 1);
    float d = texelFetch(depthTex, ip, 0).r;
    sky = isSky(d);
    return eyeAt((vec2(ip) + 0.5) / u.a.xy, d);
}
// eye space -> uv, and the view depth (clip w)
vec3 project(vec3 p) {
    vec4 cl = u.proj * vec4(p, 1.0);
    return vec3(uvOfNdc(cl.xy / cl.w), cl.w);
}
vec3 projectPrev(vec3 p) {
    vec4 cl = u.pproj * vec4(p, 1.0);
    return vec3(uvOfNdc(cl.xy / cl.w), cl.w);
}
float linW(vec3 p) { return -p.z; }

// geometric normal from the depth neighbourhood (smaller one-sided differences), facing the viewer; false: none
bool normalAt(ivec2 ip, vec3 P, out vec3 N, out float pxw) {
    bool s1, s2, s3, s4;
    vec3 Pl = eyePx(ip + ivec2(-1, 0), s1), Pr = eyePx(ip + ivec2(1, 0), s2);
    vec3 Pu = eyePx(ip + ivec2(0, -1), s3), Pd = eyePx(ip + ivec2(0, 1), s4);
    vec3 dX = length(Pr - P) < length(P - Pl) ? Pr - P : P - Pl;
    vec3 dY = length(Pd - P) < length(P - Pu) ? Pd - P : P - Pu;
    if (s2 && !s1) dX = P - Pl; else if (s1 && !s2) dX = Pr - P;
    if (s4 && !s3) dY = P - Pu; else if (s3 && !s4) dY = Pd - P;
    N = cross(dX, dY);
    float nl = length(N);
    pxw = max(0.5 * (length(dX) + length(dY)), 1e-5);
    if (nl < 1e-12) return false;
    N /= nl;
    if (dot(N, -P) < 0.0) N = -N;
    return true;
}
vec3 tangentBasisDir(vec3 N, vec2 r2) {   // cosine-weighted direction around N
    float r = sqrt(r2.x), ph = 6.2831853 * r2.y;
    vec3 T = normalize(abs(N.y) < 0.99 ? cross(N, vec3(0, 1, 0)) : cross(N, vec3(1, 0, 0)));
    vec3 B = cross(N, T);
    return normalize(T * (r * cos(ph)) + B * (r * sin(ph)) + N * sqrt(max(0.0, 1.0 - r2.x)));
}

// Screen-space ray march from eye-space point P along D for up to maxT units. Returns hit uv in xy, hit distance in z (<0: no hit).
// Steps grow geometrically (finer near the origin); thickness: the surface may be at most thick (scaled by view depth) in front of the ray.
vec3 march(vec3 P, vec3 D, float maxT, int steps, float jit, float thickScale, bool refine) {
    float U = u.d.w;
    float t0s = 0.05 * U;
    float tPrev = 0.0;
    float g = pow(maxT / t0s, 1.0 / float(steps));
    float t = t0s * (0.5 + jit);
    for (int i = 0; i < steps; i++) {
        vec3 s = P + D * t;
        vec3 pr = project(s);
        if (pr.z <= 0.01 * U || any(lessThan(pr.xy, vec2(0.0))) || any(greaterThan(pr.xy, vec2(1.0)))) return vec3(0.0, 0.0, -1.0);
        float d = texelFetch(depthTex, ivec2(pr.xy * u.a.xy), 0).r;
        if (!isSky(d)) {
            float sw = linW(eyeAt(pr.xy, d));
            float diff = pr.z - sw;                       // > 0: the ray is behind the scene surface
            float thick = thickScale * max(0.15 * U, 0.06 * sw) + 0.5 * (t - tPrev);
            if (diff > 0.02 * max(U, 0.02 * sw) && diff < thick) {
                if (refine) {
                    float lo = tPrev, hi = t;
                    for (int k = 0; k < 4; k++) {
                        float m = 0.5 * (lo + hi);
                        vec3 q = project(P + D * m);
                        float dd = texelFetch(depthTex, ivec2(clamp(q.xy, vec2(0.0), vec2(0.9999)) * u.a.xy), 0).r;
                        float qw = linW(eyeAt(q.xy, dd));
                        if (q.z > qw) hi = m; else lo = m;
                    }
                    t = hi;
                    pr = project(P + D * t);
                }
                return vec3(pr.xy, t);
            }
        }
        tPrev = t;
        t *= g;
        if (t > maxT) break;
    }
    return vec3(0.0, 0.0, -1.0);
}
