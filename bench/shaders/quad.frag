#version 450

// Push constants are tightly packed floats (16 bytes), matching bench/main.cpp.
// fill_scale (1..8) repeats a deterministic hash loop so fill-bound runs
// spend more fragment ALU without textures or engine assets.
layout(push_constant) uniform PushConstants {
    float time_s;
    float fill_scale;
    float width;
    float height;
} pc;

layout(location = 0) out vec4 out_color;

float hash11(float x) {
    return fract(sin(x) * 43758.5453123);
}

void main() {
    vec2 res = max(vec2(pc.width, pc.height), vec2(1.0));
    vec2 uv = (gl_FragCoord.xy / res) * 2.0 - 1.0;
    uv.x *= res.x / res.y;

    float t = pc.time_s;
    vec3 col = vec3(0.02, 0.03, 0.05);
    for (int i = 0; i < 5; ++i) {
        float fi = float(i);
        vec2 center = vec2(sin(t * 0.70 + fi * 1.30), cos(t * 0.50 + fi * 0.90)) * 0.55;
        float radius = 0.12 + 0.03 * fi;
        float dist = abs(length(uv - center) - radius);
        float ring = 1.0 - smoothstep(0.0, 0.020, dist);
        col += ring * vec3(0.20 + 0.12 * fi, 0.48, 0.86 - 0.10 * fi);
    }

    float stripe = 1.0 - smoothstep(0.46, 0.50, abs(fract(uv.y * 8.0 + t * 0.25) - 0.5));
    col += vec3(0.06, 0.09, 0.03) * stripe;

    int scale = int(clamp(pc.fill_scale, 1.0, 8.0));
    float acc = col.r + col.g + col.b;
    for (int s = 0; s < 8; ++s) {
        if (s >= scale) {
            break;
        }
        for (int k = 0; k < 24; ++k) {
            vec2 q = uv * (1.0 + float(s) * 0.35 + float(k) * 0.017);
            acc = hash11(acc + q.x * 19.19 + q.y * 17.17 + t + float(k + s * 24));
            acc = abs(fract(sin(acc * 12.9898 + dot(q, vec2(78.233, 45.164))) * 43758.5453) - 0.5);
        }
    }

    col += vec3(acc * 0.08);
    out_color = vec4(clamp(col, 0.0, 1.0), 1.0);
}
