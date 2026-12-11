/**
 * @file shadowAlphaMaskF.glsl
 *
 * $LicenseInfo:firstyear=2011&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2011, Linden Research, Inc.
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

/*[EXTRA_CODE_HERE]*/

out vec4 frag_color;

in vec4 post_pos;
in float target_pos_x;
in vec4 vertex_color;
in vec2 vary_texcoord0;
uniform float minimum_alpha;

#if defined(HAS_RIGGED_BINDLESS)
flat in int vary_draw_id;
#endif

void main()
{
#if defined(HAS_RIGGED_BINDLESS)
    RiggedDrawData dd = draw_data[vary_draw_id];
    bool use_bindless = (dd.diffuseHandle.x | dd.diffuseHandle.y) != 0u;
    float alpha = (use_bindless ? sampleBindless2D(dd.diffuseHandle, vary_texcoord0.xy) : diffuseLookup(vary_texcoord0.xy)).a;
    float min_a = use_bindless ? dd.params.x : minimum_alpha;
    if (alpha < min_a)
    {
        discard;
    }
#else
    float alpha = diffuseLookup(vary_texcoord0.xy).a;

    if (alpha < minimum_alpha)
    {
        discard;
    }
#endif

#if !defined(IS_FULLBRIGHT)
    alpha *= vertex_color.a;
#endif

    if (alpha < 0.05) // treat as totally transparent
    {
        discard;
    }

    if (alpha < 0.88) // treat as semi-transparent
    {
        if (fract(0.5*floor(target_pos_x / post_pos.w )) < 0.25)
        {
            discard;
        }
    }

    frag_color = vec4(1,1,1,1);
}
