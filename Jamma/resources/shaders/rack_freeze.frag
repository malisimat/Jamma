#version 330 core

in vec2 pixel;
out vec4 ColorOUT;
uniform float Opacity;
uniform vec4 RackFrame;   // quad size, centre of the top-edge control
uniform vec3 FreezeBadge; // radius, progress (-1 idle, 1 adopted), hover

const float stroke = 3.0; // Same solid edge as the VST slot nine-patch.
const vec3 slotBorder = vec3(81.0, 201.0, 189.0) / 255.0; // vst_closed.tga
const vec3 orange = vec3(1.0, 0.53, 0.12);

float coverage(float d)
{
    return 1.0 - smoothstep(-0.55, 0.55, d);
}

float segment(vec2 p, vec2 a, vec2 b)
{
    vec2 v = b - a;
    return length(p - a - v * clamp(dot(p - a, v) / dot(v, v), 0.0, 1.0));
}

void main()
{
    vec2 p = pixel - RackFrame.zw;
    float radius = FreezeBadge.x;
    float progress = FreezeBadge.y;
    float r = length(p);
    if (r > radius + 0.55)
    {
        vec2 lower = vec2(stroke * 0.5);
        vec2 upper = vec2(RackFrame.x - stroke * 0.5, RackFrame.w);
        vec2 q = abs(pixel - (upper + lower) * 0.5) - (upper - lower) * 0.5 + 6.0;
        float edge = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 6.0;
        ColorOUT = vec4(slotBorder, Opacity * coverage(abs(edge) - stroke * 0.5));
        return;
    }

    float ring = coverage(radius - stroke - r);
    float turns = r > 0.0 ? atan(p.x, p.y) / 6.2831853 : 0.0;
    // A small start mark acknowledges the request while waiting for a wrap.
    float sweep = progress < 0.0 ? 0.0 : progress == 1.0 ? 1.0 :
        coverage((fract(turns) - max(0.028, progress)) * 6.2831853 * radius);
    vec3 border = mix(slotBorder, orange, sweep);
    vec3 fill = mix(vec3(0.13, 0.15, 0.18), vec3(0.22, 0.26, 0.31), FreezeBadge.z);
    vec3 color = mix(fill, border, ring);

    // Rotate the same branch through six directions.
    vec2 arm = p * (13.5 / radius);
    float distanceToIce = radius;
    for (int i = 0; i < 6; ++i)
    {
        distanceToIce = min(distanceToIce, segment(arm, vec2(0.0), vec2(0.0, 7.5)));
        distanceToIce = min(distanceToIce, segment(vec2(abs(arm.x), arm.y), vec2(0.0, 3.5), vec2(2.2, 5.8)));
        arm = mat2(0.5, 0.8660254, -0.8660254, 0.5) * arm;
    }
    float ice = coverage(distanceToIce - 0.85);
    color = mix(color, progress == 1.0 ? orange : vec3(0.68, 0.88, 1.0), ice);
    ColorOUT = vec4(color, Opacity * coverage(r - radius) * mix(0.82, 1.0, max(ice, ring)));
}
