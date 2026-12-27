// vfx_atmo: screen-space god rays (a radial march from each pixel to the sun's screen position through the sky: bright sky counts, geometry blocks it)
// and aerial-perspective haze (distance fades the colour towards a pale sky blue that warms towards the sun). Runs on the gamma-encoded picture.
// u.m = sun uv.xy, rays strength, haze strength; u.n = haze start (units), haze density per unit, warm amount; sun_e (u.b.xyz) is the sun in eye space.
void main() {
    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec2 uv = (vec2(ip) + 0.5) / u.a.xy;
    vec4 col = texelFetch(colorTex, ip, 0);
    float d = texelFetch(depthTex, ip, 0).r;
    vec3 rgb = col.rgb;
    bool sky = isSky(d);
    vec3 sunDir = normalize(u.b.xyz);
    float U = u.d.w;
    if (u.m.w > 0.0 && !sky) {
        vec3 P = eyeAt(uv, d);
        float dist = length(P);
        float amt = (1.0 - exp(-max(dist - u.n.x, 0.0) * u.n.y)) * u.m.w;
        vec3 V = normalize(P);                                   // from the eye to the surface
        float sd = max(dot(V, sunDir), 0.0);
        vec3 hz = mix(vec3(0.60, 0.72, 0.92), vec3(1.0, 0.86, 0.62), u.n.z * pow(sd, 6.0));
        rgb = mix(rgb, hz, clamp(amt, 0.0, 0.6));
    }
    if (u.m.z > 0.0 && sunDir.z < 0.0) {                         // the sun is in front of the eye
        vec2 S = u.m.xy;
        vec2 dir = S - uv;
        float len = length(dir * vec2(u.a.x / u.a.y, 1.0));
        const int N = 32;
        vec2 stp = dir * 0.85 / float(N);
        vec2 s = uv + stp * (ign(gl_FragCoord.xy, float(u.f.y & 255u)) - 0.5);
        float acc = 0.0, decay = 1.0, wsum = 0.0;
        for (int i = 0; i < N; i++) {
            s += stp;
            if (any(lessThan(s, vec2(0.0))) || any(greaterThan(s, vec2(1.0)))) { decay *= 0.96; continue; }
            float dd = texelFetch(depthTex, ivec2(s * u.a.xy), 0).r;
            if (isSky(dd)) {
                vec3 c = texelFetch(colorTex, ivec2(s * u.a.xy), 0).rgb;
                float l = dot(c, vec3(0.299, 0.587, 0.114));
                acc += smoothstep(0.55, 0.98, l) * decay;
            }
            wsum += decay; decay *= 0.96;
        }
        acc /= max(wsum, 1.0);
        float near = 1.0 / (1.0 + 4.0 * len);                     // strongest around the sun
        float ray = acc * near * u.m.z * 1.6;
        vec3 tint = mix(vec3(1.0), vec3(1.0, 0.88, 0.66), 0.7);
        rgb += ray * tint * (1.0 - 0.6 * rgb);
    }
    o = vec4(clamp(rgb, 0.0, 1.0), col.a);
}
