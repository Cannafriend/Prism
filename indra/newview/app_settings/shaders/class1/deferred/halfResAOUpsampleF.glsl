/**
 * @file class1/deferred/halfResAOUpsampleF.glsl
 * Depth-aware 2x2 cross-bilateral upsample of half-res AO into deferredLight.g.
 * Caller masks color writes to GL_COLOR_BUFFER_BIT green channel only so shadow channels (.r/.b/.a) are preserved.
 */

/*[EXTRA_CODE_HERE]*/

out vec4 frag_color;

in vec2 vary_fragcoord;

uniform sampler2D lightMap; // half-res RG16F: r = ao, g = linear view depth

// Provided by deferredUtil.glsl:
uniform sampler2D depthMap;
uniform mat4 inv_proj;
uniform vec2 screen_res; // full-res screen dimensions

float getLinearViewDepth(float depth)
{
    float ndc_z = 2.0 * depth - 1.0;
    float z = (inv_proj[2][2] * ndc_z + inv_proj[3][2]) / (inv_proj[2][3] * ndc_z + inv_proj[3][3]);
    return -z;
}

void main()
{
    vec2 uv = vary_fragcoord.xy;
    float depth = texture(depthMap, uv).r;
    if (depth >= 0.99999)
    {
        frag_color = vec4(1.0);
        return;
    }

    float center_z = getLinearViewDepth(depth);
    if (center_z > 64.0 || center_z <= 0.0)
    {
        frag_color = vec4(1.0);
        return;
    }

    vec2 half_res = max(floor(screen_res * 0.5), vec2(1.0));
    vec2 inv_half_res = 1.0 / half_res;
    vec2 coord = uv * half_res - 0.5;
    vec2 base_coord = floor(coord);
    vec2 f = coord - base_coord;

    vec2 uv00 = clamp((base_coord + vec2(0.5, 0.5)) * inv_half_res, vec2(0.0), vec2(1.0));
    vec2 uv10 = clamp((base_coord + vec2(1.5, 0.5)) * inv_half_res, vec2(0.0), vec2(1.0));
    vec2 uv01 = clamp((base_coord + vec2(0.5, 1.5)) * inv_half_res, vec2(0.0), vec2(1.0));
    vec2 uv11 = clamp((base_coord + vec2(1.5, 1.5)) * inv_half_res, vec2(0.0), vec2(1.0));

    vec2 s00 = texture(lightMap, uv00).rg;
    vec2 s10 = texture(lightMap, uv10).rg;
    vec2 s01 = texture(lightMap, uv01).rg;
    vec2 s11 = texture(lightMap, uv11).rg;

    float inv_sigma = 1.0 / max(center_z * 0.04, 0.05);
    float w00 = ((1.0 - f.x) * (1.0 - f.y)) / (1.0 + abs(s00.g - center_z) * inv_sigma);
    float w10 = (f.x * (1.0 - f.y))         / (1.0 + abs(s10.g - center_z) * inv_sigma);
    float w01 = ((1.0 - f.x) * f.y)         / (1.0 + abs(s01.g - center_z) * inv_sigma);
    float w11 = (f.x * f.y)                 / (1.0 + abs(s11.g - center_z) * inv_sigma);

    float wsum = w00 + w10 + w01 + w11;
    float ao = (wsum > 1e-5)
        ? (s00.r * w00 + s10.r * w10 + s01.r * w01 + s11.r * w11) / wsum
        : s00.r;

    frag_color = vec4(1.0, clamp(ao, 0.0, 1.0), 1.0, 1.0);
}
