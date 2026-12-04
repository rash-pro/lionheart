#version 450
// Regularized Lucas-Kanade dense 2D optical flow for Vulkan Residual FX (Component C).
// Estimates smooth 2D displacement (in UV space) between whole game frames N-1 and N
// over a 5x5 support window with Tikhonov damping and confidence scoring.

layout(set = 0, binding = 0) uniform sampler2D prev_img;
layout(set = 0, binding = 1) uniform sampler2D cur_img;

layout(push_constant) uniform FlowPush {
    float inv_w;
    float inv_h;
    float max_uv_dx;
    float max_uv_dy;
} pc;

layout(location = 0) out vec4 out_flow;

float luma(vec3 c) {
    return dot(c, vec3(0.299, 0.587, 0.114));
}

void main() {
    vec2 uv = gl_FragCoord.xy * vec2(pc.inv_w, pc.inv_h);
    vec2 step_uv = vec2(pc.inv_w, pc.inv_h);

    float s_xx = 0.0;
    float s_yy = 0.0;
    float s_xy = 0.0;
    float s_xt = 0.0;
    float s_yt = 0.0;
    float energy = 0.0;

    for (int j = -2; j <= 2; ++j) {
        for (int i = -2; i <= 2; ++i) {
            vec2 p = uv + vec2(float(i), float(j)) * step_uv;
            float p_l = luma(texture(prev_img, p - vec2(step_uv.x, 0.0)).rgb);
            float p_r = luma(texture(prev_img, p + vec2(step_uv.x, 0.0)).rgb);
            float p_u = luma(texture(prev_img, p - vec2(0.0, step_uv.y)).rgb);
            float p_d = luma(texture(prev_img, p + vec2(0.0, step_uv.y)).rgb);

            float c_l = luma(texture(cur_img, p - vec2(step_uv.x, 0.0)).rgb);
            float c_r = luma(texture(cur_img, p + vec2(step_uv.x, 0.0)).rgb);
            float c_u = luma(texture(cur_img, p - vec2(0.0, step_uv.y)).rgb);
            float c_d = luma(texture(cur_img, p + vec2(0.0, step_uv.y)).rgb);

            float ix = 0.25 * ((p_r - p_l) + (c_r - c_l));
            float iy = 0.25 * ((p_d - p_u) + (c_d - c_u));
            float it = luma(texture(cur_img, p).rgb) - luma(texture(prev_img, p).rgb);

            float w = (i == 0 && j == 0) ? 2.0 : 1.0;
            s_xx += w * ix * ix;
            s_yy += w * iy * iy;
            s_xy += w * ix * iy;
            s_xt += w * ix * it;
            s_yt += w * iy * it;
            energy += w * abs(it);
        }
    }

    // Tikhonov regularization keeps flat/low-contrast FX stable.
    const float reg = 0.004;
    float a = s_xx + reg;
    float b = s_xy;
    float d = s_yy + reg;
    float det = a * d - b * b;

    vec2 vel = vec2(0.0);
    float conf = 0.0;
    if (det > 1e-6) {
        // Solve A * v = -b in flow-texel units, then convert to UV space.
        float vx = -(d * s_xt - b * s_yt) / det;
        float vy = -(-b * s_xt + a * s_yt) / det;
        vec2 uv_vel = vec2(vx * pc.inv_w, vy * pc.inv_h);
        vel = clamp(uv_vel, vec2(-pc.max_uv_dx, -pc.max_uv_dy), vec2(pc.max_uv_dx, pc.max_uv_dy));
        // Confidence rises with smallest eigenvalue / structure strength.
        float trace = s_xx + s_yy;
        float disc = sqrt(max(0.0, (s_xx - s_yy) * (s_xx - s_yy) + 4.0 * s_xy * s_xy));
        float eig_min = 0.5 * (trace - disc);
        conf = clamp(eig_min * 40.0, 0.0, 1.0);
    }

    out_flow = vec4(vel.x, vel.y, conf, clamp(energy / 26.0, 0.0, 1.0));
}
