/**
 * @file class1/deferred/halfResAOF.glsl
 * Half-resolution screen-space ambient occlusion pass.
 * Outputs: vec4(ao, linear_view_depth, 0.0, 1.0) into GL_RG16F target.
 */

/*[EXTRA_CODE_HERE]*/

out vec4 frag_color;

in vec2 vary_fragcoord;

uniform sampler2D noiseMap;

uniform float ssao_radius;
uniform float ssao_max_radius;
uniform float ssao_factor;
uniform float ssao_factor_inv;

// Provided by deferredUtil.glsl:
uniform sampler2D depthMap;
uniform mat4 inv_proj;
uniform vec2 screen_res;

vec4 getNorm(vec2 pos_screen);

float getDepthFast(vec2 uv)
{
    return texture(depthMap, uv).r;
}

vec3 getViewPosFast(vec2 uv, float depth)
{
    vec2 sc = uv * 2.0 - 1.0;
    float ndc_z = 2.0 * depth - 1.0;
    float inv_w = 1.0 / (inv_proj[2][3] * ndc_z + inv_proj[3][3]);
    return vec3(
        (inv_proj[0][0] * sc.x) * inv_w,
        (inv_proj[1][1] * sc.y) * inv_w,
        (inv_proj[2][2] * ndc_z + inv_proj[3][2]) * inv_w
    );
}

const vec2 AO_KERN[8] = vec2[8](
    vec2(-1.0,  0.0) * (0.125 * 0.125),
    vec2( 1.0,  0.0) * (0.250 * 0.250),
    vec2( 0.0,  1.0) * (0.375 * 0.375),
    vec2( 0.0, -1.0) * (0.500 * 0.500),
    vec2( 0.7071,  0.7071) * (0.625 * 0.625),
    vec2(-0.7071, -0.7071) * (0.750 * 0.750),
    vec2(-0.7071,  0.7071) * (0.875 * 0.875),
    vec2( 0.7071, -0.7071) * (1.000 * 1.000)
);

void main()
{
    vec2 pos_screen = vary_fragcoord.xy;
    float center_depth = getDepthFast(pos_screen);
    if (center_depth >= 0.99999)
    {
        frag_color = vec4(1.0, 65504.0, 0.0, 1.0);
        return;
    }

    vec3 pos_view = getViewPosFast(pos_screen, center_depth);
    float view_dist = -pos_view.z;
    if (view_dist > 64.0 || view_dist <= 0.0)
    {
        frag_color = vec4(1.0, clamp(view_dist, 0.0, 65504.0), 0.0, 1.0);
        return;
    }

    vec3 norm = getNorm(pos_screen).xyz;
    vec2 noise_reflect = texture(noiseMap, pos_screen * (screen_res * (1.0 / 128.0))).xy;

    float angle_hidden = 0.0;
    float points = 0.0;

    float scale = min(ssao_radius / view_dist, ssao_max_radius);
    vec2 scale_uv = scale / screen_res;

    for (int i = 0; i < 8; ++i)
    {
        vec2 samp_uv = pos_screen + scale_uv * reflect(AO_KERN[i], noise_reflect);
        float samp_depth = getDepthFast(samp_uv);
        vec3 samp_view = getViewPosFast(samp_uv, samp_depth);

        vec3 diff = pos_view - samp_view;
        float dist2 = max(dot(diff, diff), 1e-6);

        float occ = (-dot(diff, norm) > 0.05) ? 1.0 : 0.0;
        angle_hidden += occ * min(1.0 / dist2, ssao_factor_inv);
        points += (diff.z > -1.0) ? 1.0 : 0.0;
    }

    float ao = 1.0;
    if (points > 0.0)
    {
        ao = 1.0 - min(ssao_factor * angle_hidden / points, 1.0);
    }

    frag_color = vec4(clamp(ao, 0.0, 1.0), clamp(view_dist, 0.0, 65504.0), 0.0, 1.0);
}
