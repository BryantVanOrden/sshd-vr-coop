// vfx_ao pass 2: bilateral blur of the AO image, upsampled, multiplied into the scene colour (ported from the sister project's postfx/gtao_apply.frag).
// The AO fades out with distance and is not applied to the sky. The colour is gamma-encoded: the multiplier is applied as m^0.45 (about linear light).
void main() {
    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec4 col = texelFetch(colorTex, ip, 0);
    vec2 uv = (vec2(ip) + 0.5) / u.a.xy;
    float d = texelFetch(depthTex, ip, 0).r;
    if (isSky(d)) { o = (u.f.w & 255u) == 1u ? vec4(1.0) : col; return; }
    float dist = length(eyeAt(uv, d));
    vec2 ap = uv * u.a.zw - 0.5;
    ivec2 ab = ivec2(floor(ap + 0.5));
    float sum = 0.0, wsum = 0.0;
    float tol = 0.05 * dist + 0.03 * u.d.w;
    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++) {
            ivec2 t = clamp(ab + ivec2(x, y), ivec2(0), ivec2(u.a.zw) - 1);
            vec2 v = texelFetch(texA, t, 0).rg;
            vec2 dd = vec2(t) - ap;
            float ws = exp(-dot(dd, dd) * 0.5);
            float wd = v.g > 0.0 ? exp(-abs(v.g - dist) / tol) : 0.0;
            sum += v.r * ws * wd;
            wsum += ws * wd;
        }
    float ao = wsum > 1e-4 ? sum / wsum : 1.0;
    float fadeW = 1.0 - smoothstep(u.e.w, u.g.w, dist);
    float m = mix(1.0, pow(clamp(ao, 0.0, 1.0), u.e.z), u.e.y * fadeW);
    o = (u.f.w & 255u) == 1u ? vec4(vec3(m), col.a) : vec4(col.rgb * pow(m, 0.45), col.a);
}
