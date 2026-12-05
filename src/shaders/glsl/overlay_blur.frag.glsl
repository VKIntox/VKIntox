#version 450

layout(set = 0, binding = 0) uniform sampler2D blurSource;

layout(location = 0) in vec2 textureCoord;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform BlurParams {
    vec2  halfpixel;  // UV half-texel for this pass
    float radius;     // blur radius in halfpixels
    float upsample;   // 0 = downsample (blur1), 1 = upsample (blur2)
} params;

void main()
{
    vec2 uv = params.upsample > 0.5 ? textureCoord * 0.5 : textureCoord * 2.0;
    vec2 offset = params.halfpixel * params.radius;
    vec4 color;

    if (params.upsample > 0.5)
    {
        // Upsample: 3x3 weighted tent, corners and edges at 2x.
        vec4 sum = texture(blurSource, uv + vec2(-offset.x * 2.0, 0.0));
        sum += texture(blurSource, uv + vec2(-offset.x,  offset.y)) * 2.0;
        sum += texture(blurSource, uv + vec2(0.0,        offset.y * 2.0));
        sum += texture(blurSource, uv + vec2(offset.x,   offset.y)) * 2.0;
        sum += texture(blurSource, uv + vec2(offset.x * 2.0, 0.0));
        sum += texture(blurSource, uv + vec2(offset.x,  -offset.y)) * 2.0;
        sum += texture(blurSource, uv + vec2(0.0,       -offset.y * 2.0));
        sum += texture(blurSource, uv + vec2(-offset.x, -offset.y)) * 2.0;
        color = sum / 12.0;
    }
    else
    {
        // Downsample: centre at 4x plus the four diagonal neighbours.
        vec4 sum = texture(blurSource, uv) * 4.0;
        sum += texture(blurSource, uv - offset.xy);
        sum += texture(blurSource, uv + offset.xy);
        sum += texture(blurSource, uv + vec2(offset.x, -offset.y));
        sum += texture(blurSource, uv - vec2(offset.x, -offset.y));
        color = sum / 8.0;
    }

    // opaque backdrop: the surface tint is applied by the window on top
    outColor = vec4(color.rgb, 1.0);
}
