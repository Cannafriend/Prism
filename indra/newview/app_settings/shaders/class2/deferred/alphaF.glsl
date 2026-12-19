/**
 * @file alphaF.glsl
 *
 * $LicenseInfo:firstyear=2007&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2007, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

//class2/deferred/alphaF.glsl

/*[EXTRA_CODE_HERE]*/

#define INDEXED 1
#define NON_INDEXED 2
#define NON_INDEXED_NO_COLOR 3

out vec4 frag_color;

uniform mat3 env_mat;
uniform vec3 sun_dir;
uniform vec3 moon_dir;
uniform int classic_mode;

#ifdef USE_DIFFUSE_TEX
uniform sampler2D diffuseMap;
#endif

#if defined(HAS_RIGGED_BINDLESS) && !defined(IS_HUD) && !defined(IS_AVATAR_SKIN) && !defined(FOR_IMPOSTOR)
flat in int vary_draw_id;
#endif

in vec3 vary_fragcoord;
in vec3 vary_position;
in vec2 vary_texcoord0;
in vec3 vary_norm;

#ifdef USE_VERTEX_COLOR
in vec4 vertex_color; //vertex color should be treated as sRGB
#endif

uniform float minimum_alpha;

uniform mat4 proj_mat;
uniform mat4 inv_proj;
uniform vec2 screen_res;
uniform int sun_up_factor;
uniform vec4 light_position[18];
uniform vec3 light_direction[18];
uniform vec4 light_attenuation[18];
uniform vec3 light_diffuse[18];

void waterClip(vec3 pos);

vec3 srgb_to_linear(vec3 c);
vec3 linear_to_srgb(vec3 c);

vec4 applySkyAndWaterFog(vec3 pos, vec3 additive, vec3 atten, vec4 color);
void calcAtmosphericVarsLinear(vec3 inPositionEye, vec3 norm, vec3 light_dir, out vec3 sunlit, out vec3 amblit, out vec3 atten, out vec3 additive);

#ifdef HAS_SUN_SHADOW
float sampleDirectionalShadow(vec3 pos, vec3 norm, vec2 pos_screen);
#endif

float getAmbientClamp();

void mirrorClip(vec3 pos);

void sampleReflectionProbesLegacy(inout vec3 ambenv, inout vec3 glossenv, inout vec3 legacyenv,
        vec2 tc, vec3 pos, vec3 norm, float glossiness, float envIntensity, bool transparent, vec3 amblit_linear);

vec3 calcPointLightOrSpotLight(vec3 light_col, vec3 diffuse, vec3 v, vec3 n, vec4 lp, vec3 ln, float la, float fa, float is_pointlight, float ambiance)
{
    if (dot(light_col, light_col) <= 0.0 || la <= 0.0)
    {
        return vec3(0.0);
    }

    // SL-14895 inverted attenuation work-around
    float falloff_factor = (12.0 * fa) - 9.0;
    float inverted_la = falloff_factor / la;
    if (inverted_la <= 0.0)
    {
        return vec3(0.0);
    }

    vec3 lv = lp.xyz - v;
    float dist_sq = dot(lv, lv);
    if (dist_sq >= inverted_la * inverted_la || dist_sq <= 0.0)
    {
        return vec3(0.0);
    }

    vec3 col = vec3(0.0);
    float inv_dist = inversesqrt(dist_sq);
    float dist = (dist_sq * inv_dist) / inverted_la;
    lv *= inv_dist;

    //distance attenuation
    float dist_atten = clamp(1.0-(dist-1.0*(1.0-fa))/fa, 0.0, 1.0);
    dist_atten *= dist_atten;
    dist_atten *= 2.0f;

    if (dist_atten <= 0.0)
    {
        return col;
    }

    // spotlight coefficient.
    float spot = max(dot(-ln, lv), is_pointlight);
    float da = spot * spot * dot(n, lv);
    da = max(0.0, da);

    if (da > 0.0)
    {
        float lit = clamp(da * dist_atten, 0.0, 1.0);
        col = lit * light_col * diffuse;
    }
    float final_scale = 1.0;
    if (classic_mode > 0)
        final_scale = 0.9;
    return max(col * final_scale, vec3(0.0));
}

void main()
{
    mirrorClip(vary_position);

    vec2 frag = vary_fragcoord.xy/vary_fragcoord.z*0.5+0.5;

    vec4 pos = vec4(vary_position, 1.0);
#ifndef IS_AVATAR_SKIN
    // clip against water plane unless this is a legacy avatar skin
    waterClip(pos.xyz);
#endif
    vec3 norm = vary_norm;

#if defined(HAS_RIGGED_BINDLESS) && !defined(IS_HUD) && !defined(IS_AVATAR_SKIN) && !defined(FOR_IMPOSTOR)
    uvec2 dh = draw_data[vary_draw_id].diffuseHandle;
    vec4 diffuse_tap;
    if ((dh.x | dh.y) != 0u)
    {
        diffuse_tap = sampleBindless2D(dh, vary_texcoord0.xy);
    }
    else
    {
#ifdef USE_DIFFUSE_TEX
        diffuse_tap = texture(diffuseMap, vary_texcoord0.xy);
#elif defined(USE_INDEXED_TEX)
        diffuse_tap = diffuseLookup(vary_texcoord0.xy);
#else
        diffuse_tap = vec4(1.0);
#endif
    }
#else
#ifdef USE_DIFFUSE_TEX
    vec4 diffuse_tap = texture(diffuseMap,vary_texcoord0.xy);
#endif

#ifdef USE_INDEXED_TEX
    vec4 diffuse_tap = diffuseLookup(vary_texcoord0.xy);
#endif
#endif

    vec4 diffuse_srgb = diffuse_tap;

#ifdef FOR_IMPOSTOR
    vec4 color;
    color.rgb = diffuse_srgb.rgb;
    color.a = 1.0;

    float final_alpha = diffuse_srgb.a * vertex_color.a;
    diffuse_srgb.rgb *= vertex_color.rgb;

    // Insure we don't pollute depth with invis pixels in impostor rendering
    //
    if (final_alpha < minimum_alpha)
    {
        discard;
    }

    color.rgb = diffuse_srgb.rgb;
    color.a = final_alpha;

#else // FOR_IMPOSTOR

    float final_alpha = diffuse_srgb.a;
#ifdef USE_VERTEX_COLOR
    final_alpha *= vertex_color.a;
#endif

    // Discard fully transparent pixels BEFORE expensive 4-cascade shadow PCF,
    // reflection probe IBL, and local-light evaluations.
    if (final_alpha < max(minimum_alpha, 0.004))
    {
        discard;
    }

    vec3 light_dir = (sun_up_factor == 1) ? sun_dir: moon_dir; // TODO -- factor out "sun_up_factor" and just send in the appropriate light vector

    float da = dot(norm.xyz, light_dir.xyz);
          da = clamp(da, -1.0, 1.0);
    float final_da = clamp(da, 0.0f, 1.0f);

    float shadow = 1.0f;
#ifdef HAS_SUN_SHADOW
    // Exact lossless skip: when final_da <= 0 (facing away from sun/moon), min(final_da, shadow) == 0 regardless of shadow.
    if (final_da > 0.001)
    {
        shadow = sampleDirectionalShadow(pos.xyz, norm.xyz, frag);
    }
#endif

#ifdef USE_VERTEX_COLOR
    diffuse_srgb.rgb *= vertex_color.rgb;
#endif // USE_VERTEX_COLOR

    vec4 diffuse_linear = vec4(srgb_to_linear(diffuse_srgb.rgb), diffuse_srgb.a);

    vec3 sunlit;
    vec3 amblit;
    vec3 additive;
    vec3 atten;

    calcAtmosphericVarsLinear(pos.xyz, norm, light_dir, sunlit, amblit, additive, atten);
    if (classic_mode > 0)
        sunlit *= 1.35;
    vec3 sunlit_linear = sunlit;
    vec3 amblit_linear = amblit;

    vec3 irradiance = amblit;
    vec3 glossenv = vec3(0.0);
    vec3 legacyenv = vec3(0.0);
    sampleReflectionProbesLegacy(irradiance, glossenv, legacyenv, frag, pos.xyz, norm.xyz, 0.0, 0.0, true, amblit_linear);

    vec4 color = vec4(0.0);

    color.a   = final_alpha;

    color.rgb = irradiance;
    if (classic_mode > 0)
    {
        final_da = pow(final_da,1.2);
        vec3 sun_contrib = vec3(min(final_da, shadow));

        color.rgb = srgb_to_linear(color.rgb * 0.9 + linear_to_srgb(sun_contrib) * sunlit_linear * 0.7);
        sunlit_linear = srgb_to_linear(sunlit_linear);
    }
    else
    {
        vec3 sun_contrib = min(final_da, shadow) * sunlit_linear;
        color.rgb += sun_contrib;
    }

    color.rgb *= diffuse_linear.rgb;

    vec4 light = vec4(0,0,0,0);

   #define LIGHT_LOOP(i) light.rgb += calcPointLightOrSpotLight(light_diffuse[i].rgb, diffuse_linear.rgb, pos.xyz, norm, light_position[i], light_direction[i].xyz, light_attenuation[i].x, light_attenuation[i].y, light_attenuation[i].z, light_attenuation[i].w);

    LIGHT_LOOP(1)
    for (int i = 2; i < 18; ++i)
    {
        if (dot(light_diffuse[i].rgb, light_diffuse[i].rgb) <= 0.0)
        {
            break;
        }
        LIGHT_LOOP(i)
    }

    // sum local light contrib in linear colorspace
    color.rgb += light.rgb;

    color.rgb = applySkyAndWaterFog(pos.xyz, additive, atten, color).rgb;

#endif // #else // FOR_IMPOSTOR
    float final_scale = 1;
    if (classic_mode > 0)
        final_scale = 1.1;
#ifdef IS_HUD
    color.rgb = linear_to_srgb(color.rgb);
    final_scale = 1;
#endif

    color.rgb *= final_scale;
    frag_color = max(color, vec4(0));
}

