// A simple boxing ring drawn by the graphics chip (our own drawing, no game data).
static const char *kVertex = R"(#version 300 es
void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }
)";
static const char *kFragment = R"(#version 300 es
precision highp float;
uniform vec2 size; uniform float time; out vec4 color;
float seg(vec2 p, vec2 a, vec2 b) { vec2 d = b - a; float h = clamp(dot(p - a, d) / dot(d, d), 0.0, 1.0); return length(p - a - d * h); }
vec2 view(vec3 q) { float a = 0.35 * sin(time * 0.4); q.xz = mat2(cos(a), sin(a), -sin(a), cos(a)) * q.xz; float z = q.z + 5.2; return vec2(q.x, q.y - 1.35) * 2.1 / z; }
void main() {
    vec2 p = (gl_FragCoord.xy * 2.0 - size) / size.y;
    vec3 c = mix(vec3(0.02, 0.025, 0.05), vec3(0.07, 0.09, 0.16), smoothstep(-1.0, 1.0, p.y));
    for (int i = 0; i < 3; ++i) { float x = float(i - 1) * 0.95; float y = 1.05 - p.y; float w = 0.05 + y * 0.32;
        c += vec3(0.32, 0.31, 0.26) * smoothstep(w, 0.0, abs(p.x - x * (1.0 - y * 0.35))) * exp(-y * 1.1); }
    float a = 0.35 * sin(time * 0.4); float t = p.y / 2.1;
    if (t < -0.02) { float z = -1.35 / t; vec2 f = vec2(p.x / 2.1 * z, z - 5.2); f = mat2(cos(a), -sin(a), sin(a), cos(a)) * f;
        vec2 e = abs(f); float inside = max(e.x, e.y);
        if (inside < 2.2) { float light = 1.15 - 0.22 * length(f); vec3 mat_ = vec3(0.16, 0.36, 0.55) * light;
            float ring = abs(length(f) - 0.95); mat_ = mix(vec3(0.85, 0.88, 0.92) * light, mat_, smoothstep(0.03, 0.05, ring)); c = mat_; }
        else if (inside < 2.4) c = vec3(0.45, 0.08, 0.09); }
    vec2 k[4]; k[0] = vec2(-2.2, 2.2); k[1] = vec2(2.2, 2.2); k[2] = vec2(2.2, -2.2); k[3] = vec2(-2.2, -2.2);
    float px = 2.0 / size.y;
    for (int i = 0; i < 4; ++i) { vec2 m = k[i], n = k[(i + 1) & 3];
        for (int r = 0; r < 3; ++r) { float h = 0.55 + 0.4 * float(r);
            float d = seg(p, view(vec3(m.x, h, m.y)), view(vec3(n.x, h, n.y)));
            vec3 rope = r == 0 ? vec3(0.85, 0.15, 0.17) : r == 1 ? vec3(0.92) : vec3(0.2, 0.42, 0.9);
            c = mix(rope, c, smoothstep(0.008, 0.008 + 2.0 * px, d)); } }
    for (int i = 0; i < 4; ++i) { float d = seg(p, view(vec3(k[i].x, 0.0, k[i].y)), view(vec3(k[i].x, 1.5, k[i].y)));
        c = mix((i & 1) == 0 ? vec3(0.8, 0.13, 0.15) : vec3(0.9), c, smoothstep(0.03, 0.03 + 2.0 * px, d)); }
    color = vec4(c, 1.0);
})";
