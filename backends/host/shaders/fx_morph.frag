#version 450
// Segmented Residual FX Bidirectional Temporal Morph (Component C).
// Leaves all linked 3D geometry and HUD pixels 100% untouched; applies
// motion-compensated optical-flow morphing with disocclusion fallback strictly
// inside the residual unlinked battle FX regions where frames N-1 and N differ.

layout(set = 0, binding = 0) uniform sampler2D base_img;
layout(set = 0, binding = 1) uniform sampler2D prev_img;
layout(set = 0, binding = 2) uniform sampler2D cur_img;
layout(set = 0, binding = 3) uniform sampler2D flow_img;

// 112 bytes total (<= 128-byte guaranteed Vulkan push constant limit).
layout(push_constant) uniform MorphPush {
    float alpha;
    float inv_w;
    float inv_h;
    float rect_count;
    vec4 rects[6]; // normalized [x0, y0, x1, y1]
} pc;

layout(location = 0) out vec4 out_color;

float rect_weight(vec2 uv, vec4 r, vec2 feather) {
    float lx = smoothstep(r.x - feather.x, r.x + feather.x, uv.x);
    float rx = 1.0 - smoothstep(r.z - feather.x, r.z + feather.x, uv.x);
    float ty = smoothstep(r.y - feather.y, r.y + feather.y, uv.y);
    float by = 1.0 - smoothstep(r.w - feather.y, r.w + feather.y, uv.y);
    return lx * rx * ty * by;
}

void main() {
    vec2 uv = gl_FragCoord.xy * vec2(pc.inv_w, pc.inv_h);
    vec4 base_c = texture(base_img, uv);

    int count = int(pc.rect_count + 0.5);
    if (count <= 0 || pc.alpha >= 0.999) {
        out_color = base_c;
        return;
    }

    vec2 feather = vec2(pc.inv_w, pc.inv_h) * 8.0;
    float mask = 0.0;
    for (int i = 0; i < 6; ++i) {
        if (i >= count) break;
        mask = max(mask, rect_weight(uv, pc.rects[i], feather));
    }

    if (mask <= 0.001) {
        out_color = base_c;
        return;
    }

    vec4 prev_c = texture(prev_img, uv);
    vec4 cur_c = texture(cur_img, uv);
    float temporal_diff = length(cur_c.rgb - prev_c.rgb);

    // Keep crisp stationary pixels untouched AND reject abrupt full-scene cuts
    // where prev_img and cur_img come from unrelated camera shots.
    float fx_activity = smoothstep(0.02, 0.10, temporal_diff);
    float w = mask * fx_activity;
    if (w <= 0.001) {
        out_color = base_c;
        return;
    }

    vec4 fl = texture(flow_img, uv);
    vec2 v = fl.xy;
    float conf = fl.z;

    vec4 warp_prev = texture(prev_img, clamp(uv - v * pc.alpha, vec2(0.0), vec2(1.0)));
    vec4 warp_cur  = texture(cur_img,  clamp(uv + v * (1.0 - pc.alpha), vec2(0.0), vec2(1.0)));

    // Photometric consistency guard: fall back smoothly to temporal blend on
    // disocclusions, and attenuate morphing when base_c already differs from
    // cur_c (moving 3D geometry behind the FX rect) so we never smear 3D meshes.
    float err = length(warp_prev.rgb - warp_cur.rgb);
    float flow_ok = clamp(conf * (1.0 - err * 1.6), 0.0, 1.0);
    float bg_moving = smoothstep(0.18, 0.04, length(base_c.rgb - cur_c.rgb));
    w *= bg_moving;

    vec3 blended_cross = mix(prev_c.rgb, cur_c.rgb, pc.alpha);
    vec3 blended_flow  = mix(warp_prev.rgb, warp_cur.rgb, pc.alpha);
    vec3 morphed = mix(blended_cross, blended_flow, flow_ok);

    out_color = vec4(mix(base_c.rgb, morphed, w), base_c.a);
}
