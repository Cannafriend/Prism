/**
 * @file objectSkinV.glsl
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

in vec4 weight4;

#ifdef HAS_RIGGED_SSBO
layout(std430, binding = 0) readonly buffer AvatarBonePaletteSSBO
{
    vec4 bone_rows[];
};
#else
layout (std140) uniform AvatarMatrixPalette
{
    mat3x4 matrixPalette[MAX_JOINTS_PER_MESH_OBJECT];
};
#endif

mat4 getObjectSkinnedTransform()
{
#ifdef HAS_RIGGED_SSBO
    uint base = uint(gl_BaseInstanceARB);
    if (base == 0xFFFFFFFFu)
    {
        return mat4(1.0);
    }
#endif
    vec4 w = fract(weight4);
    vec4 index = floor(weight4);

    index = min(index, vec4(MAX_JOINTS_PER_MESH_OBJECT-1));
    index = max(index, vec4( 0.0));

    w *= 1.0/(w.x+w.y+w.z+w.w);

    int i1 = int(index.x);
    int i2 = int(index.y);
    int i3 = int(index.z);
    int i4 = int(index.w);

#ifdef HAS_RIGGED_SSBO
    uint b1 = base + uint(i1) * 3u;
    uint b2 = base + uint(i2) * 3u;
    uint b3 = base + uint(i3) * 3u;
    uint b4 = base + uint(i4) * 3u;

    vec4 r0 = bone_rows[b1 + 0u] * w.x + bone_rows[b2 + 0u] * w.y + bone_rows[b3 + 0u] * w.z + bone_rows[b4 + 0u] * w.w;
    vec4 r1 = bone_rows[b1 + 1u] * w.x + bone_rows[b2 + 1u] * w.y + bone_rows[b3 + 1u] * w.z + bone_rows[b4 + 1u] * w.w;
    vec4 r2 = bone_rows[b1 + 2u] * w.x + bone_rows[b2 + 2u] * w.y + bone_rows[b3 + 2u] * w.z + bone_rows[b4 + 2u] * w.w;

    mat4 ret;
    ret[0] = vec4(r0.xyz, 0.0);
    ret[1] = vec4(r1.xyz, 0.0);
    ret[2] = vec4(r2.xyz, 0.0);
    ret[3] = vec4(r0.w, r1.w, r2.w, 1.0);
    return ret;
#else
    mat3x4 m = matrixPalette[i1] * w.x;
    m += matrixPalette[i2] * w.y;
    m += matrixPalette[i3] * w.z;
    m += matrixPalette[i4] * w.w;

    mat4 ret;
    ret[0] = vec4(m[0].xyz, 0.0);
    ret[1] = vec4(m[1].xyz, 0.0);
    ret[2] = vec4(m[2].xyz, 0.0);
    ret[3] = vec4(m[0].w, m[1].w, m[2].w, 1.0);

    return ret;

#ifdef IS_AMD_CARD
   // If it's AMD make sure the GLSL compiler sees the arrays referenced once by static index. Otherwise it seems to optimise the storage awawy which leads to unfun crashes and artifacts.
   mat3x4 dummy1 = matrixPalette[0];
   mat3x4 dummy2 = matrixPalette[MAX_JOINTS_PER_MESH_OBJECT-1];
#endif
#endif
}

