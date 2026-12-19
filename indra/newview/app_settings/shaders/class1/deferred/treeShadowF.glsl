/**
 * @file treeShadowF.glsl
 *
 * $LicenseInfo:firstyear=2005&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2005, Linden Research, Inc.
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

uniform float minimum_alpha;

uniform sampler2D diffuseMap;

in vec2 vary_texcoord0;

#if defined(HAS_RIGGED_BINDLESS)
flat in int vary_draw_id;
#endif

void main()
{
#if defined(HAS_RIGGED_BINDLESS)
    RiggedDrawData dd = draw_data[vary_draw_id];
    bool use_bindless = (dd.diffuseHandle.x | dd.diffuseHandle.y) != 0u;
    float alpha = (use_bindless ? sampleBindless2D(dd.diffuseHandle, vary_texcoord0.xy) : texture(diffuseMap, vary_texcoord0.xy)).a;
    float min_a = use_bindless ? dd.params.x : minimum_alpha;
    if (alpha < min_a)
    {
        discard;
    }
#else
    float alpha = texture(diffuseMap, vary_texcoord0.xy).a;

    if (alpha < minimum_alpha)
    {
        discard;
    }
#endif

    frag_color = vec4(1,1,1,1);
}
