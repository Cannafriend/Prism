#include "linden_common.h"
#include "llbc7compressor.h"
#include "llgl.h"
#include "llglheaders.h"
#include "llglslshader.h"
#include "llrender.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <unordered_map>

namespace
{
    std::atomic<U64> sBC7CompressCount{ 0 };
    std::atomic<U64> sBC7CompressErrors{ 0 };
    std::atomic<U64> sBC7DownscaleCount{ 0 };
    std::atomic<U64> sBC7DownscaleErrors{ 0 };
    std::atomic<U32> sBC7LastGLError{ 0 };

    GLuint sBC7Program = 0;
    GLint  sLocMip = -1;
    GLint  sLocSz = -1;

    GLuint sBC1Program = 0;
    GLint  sBC1LocMip = -1;
    GLint  sBC1LocSz = -1;
    bool   sHasS3TC = false;

    static constexpr U32 SCRATCH_RING_SIZE = 16;
    static constexpr U32 SRC_BUCKET_RING = 8;
    struct ScratchSrcBucket
    {
        GLuint tex[SRC_BUCKET_RING] = {};
        S32 levels = 0;
        U32 cursor = 0;
    };
    struct ScratchOutSlot { GLuint tex = 0; S32 dim = 0; S32 levels = 0; };
    std::unordered_map<U64, ScratchSrcBucket> sScratchSrcBuckets;
    ScratchOutSlot sScratchOutPool[SCRATCH_RING_SIZE];
    ScratchOutSlot sScratchBC1OutPool[SCRATCH_RING_SIZE];
    GLuint sUploadPBO[SCRATCH_RING_SIZE] = {};
    U32 sScratchRingCursor = 0;

    S32    sSupportedState = -1; // -1 = untested, 0 = unsupported, 1 = supported
    thread_local bool sInBatch = false;
    thread_local bool sBatchDirty = false;
    thread_local U32  sBatchUploads = 0u;

    // OpenGL 4.3 Compute Shader: Fast Opaque BC1 (DXT1 4-color) Encoder (1 thread = 4x4 block -> 8-byte uvec2)
    // Used for opaque 3-channel GL_RGB textures: 0.5 B/px (2x less VRAM & bandwidth than BC7, 8x less than RGBA8).
    const char* sBC1ComputeSource = R"GLSL(
#version 430 core
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) uniform sampler2D uSrcTex;
layout(binding = 0, rg32ui) writeonly uniform uimage2D uOutBlocks;

uniform int uMipLevel;
uniform ivec2 uMipSize;

uint packRGB565(vec3 c)
{
    uint r = uint(clamp(c.r * 31.0 + 0.5, 0.0, 31.0));
    uint g = uint(clamp(c.g * 63.0 + 0.5, 0.0, 63.0));
    uint b = uint(clamp(c.b * 31.0 + 0.5, 0.0, 31.0));
    return (r << 11u) | (g << 5u) | b;
}

vec3 unpackRGB565(uint c)
{
    float r = float((c >> 11u) & 31u) * (1.0 / 31.0);
    float g = float((c >> 5u) & 63u) * (1.0 / 63.0);
    float b = float(c & 31u) * (1.0 / 31.0);
    return vec3(r, g, b);
}

void main()
{
    ivec2 blkCoord = ivec2(gl_GlobalInvocationID.xy);
    ivec2 numBlocks = (uMipSize + ivec2(3)) >> 2;
    if (blkCoord.x >= numBlocks.x || blkCoord.y >= numBlocks.y)
    {
        return;
    }

    ivec2 basePx = blkCoord * 4;
    vec3 px[16];
    vec3 minC = vec3(1.0);
    vec3 maxC = vec3(0.0);

    for (int y = 0; y < 4; ++y)
    {
        int py = min(basePx.y + y, uMipSize.y - 1);
        for (int x = 0; x < 4; ++x)
        {
            int px_x = min(basePx.x + x, uMipSize.x - 1);
            vec3 c = texelFetch(uSrcTex, ivec2(px_x, py), uMipLevel).rgb;
            int k = y * 4 + x;
            px[k] = c;
            minC = min(minC, c);
            maxC = max(maxC, c);
        }
    }

    // Standard 1/16 bounding-box inset reduces quantization MSE
    vec3 inset = (maxC - minC) * (1.0 / 16.0);
    minC = clamp(minC + inset, vec3(0.0), vec3(1.0));
    maxC = clamp(maxC - inset, vec3(0.0), vec3(1.0));

    uint c0 = packRGB565(maxC);
    uint c1 = packRGB565(minC);
    if (c0 < c1)
    {
        uint tmp = c0;
        c0 = c1;
        c1 = tmp;
    }

    uint idxWord = 0u;
    if (c0 > c1)
    {
        vec3 p0 = unpackRGB565(c0);
        vec3 p1 = unpackRGB565(c1);
        vec3 p2 = (2.0 * p0 + p1) * (1.0 / 3.0);
        vec3 p3 = (p0 + 2.0 * p1) * (1.0 / 3.0);

        for (int k = 0; k < 16; ++k)
        {
            vec3 c = px[k];
            vec3 d0 = c - p0; float e0 = dot(d0, d0);
            vec3 d1 = c - p1; float e1 = dot(d1, d1);
            vec3 d2 = c - p2; float e2 = dot(d2, d2);
            vec3 d3 = c - p3; float e3 = dot(d3, d3);

            uint bestIdx = 0u;
            float bestE = e0;
            if (e1 < bestE) { bestE = e1; bestIdx = 1u; }
            if (e2 < bestE) { bestE = e2; bestIdx = 2u; }
            if (e3 < bestE) { bestIdx = 3u; }
            idxWord |= (bestIdx << uint(k * 2));
        }
    }

    imageStore(uOutBlocks, blkCoord, uvec4(c0 | (c1 << 16u), idxWord, 0u, 0u));
}
)GLSL";

    // OpenGL 4.3 Compute Shader: Fast BC7 Mode 6 Encoder (1 thread = one 4x4 block -> 16-byte uvec4)
    // Mode 6 layout (128 bits):
    //   [0..6]    : 0b1000000 (mode 6 = 0x40)
    //   [7..13]   : R0 (7 bits)
    //   [14..20]  : R1 (7 bits)
    //   [21..27]  : G0 (7 bits)
    //   [28..34]  : G1 (7 bits)
    //   [35..41]  : B0 (7 bits)
    //   [42..48]  : B1 (7 bits)
    //   [49..55]  : A0 (7 bits)
    //   [56..62]  : A1 (7 bits)
    //   [63]      : P0 (1 bit)
    //   [64]      : P1 (1 bit)
    //   [65..67]  : anchor index 0 (3 bits, MSB implicitly 0)
    //   [68..127] : indices 1..15 (15 x 4 bits = 60 bits)
    const char* sBC7ComputeSource = R"GLSL(
#version 430 core
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) uniform sampler2D uSrcTex;
layout(binding = 0, rgba32ui) writeonly uniform uimage2D uOutBlocks;

uniform int uMipLevel;
uniform ivec2 uMipSize;

const float BC7_WEIGHTS4[16] = float[16](
    0.0/64.0,  4.0/64.0,  9.0/64.0, 13.0/64.0,
   17.0/64.0, 21.0/64.0, 26.0/64.0, 30.0/64.0,
   34.0/64.0, 38.0/64.0, 43.0/64.0, 47.0/64.0,
   51.0/64.0, 55.0/64.0, 60.0/64.0, 64.0/64.0
);

void putBits(inout uvec4 blk, uint bitPos, uint numBits, uint val)
{
    uint word = bitPos >> 5u;
    uint shift = bitPos & 31u;
    uint mask = (numBits == 32u) ? 0xFFFFFFFFu : ((1u << numBits) - 1u);
    uint v = val & mask;
    blk[word] |= (v << shift);
    if (shift + numBits > 32u)
    {
        blk[word + 1u] |= (v >> (32u - shift));
    }
}

void main()
{
    ivec2 blkCoord = ivec2(gl_GlobalInvocationID.xy);
    ivec2 numBlocks = (uMipSize + ivec2(3)) >> 2;
    if (blkCoord.x >= numBlocks.x || blkCoord.y >= numBlocks.y)
    {
        return;
    }

    ivec2 basePx = blkCoord * 4;
    vec4 px[16];
    vec4 minC = vec4(255.0);
    vec4 maxC = vec4(0.0);
    vec4 meanC = vec4(0.0);

    for (int y = 0; y < 4; ++y)
    {
        int py = min(basePx.y + y, uMipSize.y - 1);
        for (int x = 0; x < 4; ++x)
        {
            int px_x = min(basePx.x + x, uMipSize.x - 1);
            vec4 c = texelFetch(uSrcTex, ivec2(px_x, py), uMipLevel) * 255.0;
            int k = y * 4 + x;
            px[k] = c;
            minC = min(minC, c);
            maxC = max(maxC, c);
            meanC += c;
        }
    }
    meanC *= (1.0 / 16.0);

    // Covariance-guided principal axis refinement starting from bounding-box diagonal
    vec4 axis = maxC - minC;
    float axisLenSq = dot(axis, axis);
    if (axisLenSq > 1e-4)
    {
        vec4 cov = vec4(0.0);
        for (int k = 0; k < 16; ++k)
        {
            vec4 d = px[k] - meanC;
            float proj = dot(d, axis);
            cov += d * proj;
        }
        float covLenSq = dot(cov, cov);
        if (covLenSq > 1e-4)
        {
            axis = cov * inversesqrt(covLenSq);
            float tMin = 1e9;
            float tMax = -1e9;
            for (int k = 0; k < 16; ++k)
            {
                float t = dot(px[k] - meanC, axis);
                tMin = min(tMin, t);
                tMax = max(tMax, t);
            }
            minC = clamp(meanC + axis * tMin, vec4(0.0), vec4(255.0));
            maxC = clamp(meanC + axis * tMax, vec4(0.0), vec4(255.0));
        }
    }

    // Quantize endpoints to 8-bit, then derive 7-bit endpoints + optimal shared p-bit per endpoint
    ivec4 e0i = ivec4(round(minC));
    ivec4 e1i = ivec4(round(maxC));

    uint p0 = uint(((e0i.r & 1) + (e0i.g & 1) + (e0i.b & 1) + (e0i.a & 1)) >= 2);
    uint p1 = uint(((e1i.r & 1) + (e1i.g & 1) + (e1i.b & 1) + (e1i.a & 1)) >= 2);

    uvec4 ep0_7 = uvec4(clamp(e0i, ivec4(0), ivec4(255))) >> 1u;
    uvec4 ep1_7 = uvec4(clamp(e1i, ivec4(0), ivec4(255))) >> 1u;

    vec4 q0 = vec4((ep0_7 << 1u) | uvec4(p0));
    vec4 q1 = vec4((ep1_7 << 1u) | uvec4(p1));

    vec4 dir = q1 - q0;
    float denom = dot(dir, dir);
    float invDenom = (denom > 1e-5) ? (1.0 / denom) : 0.0;

    uint idx[16];
    for (int k = 0; k < 16; ++k)
    {
        float t = clamp(dot(px[k] - q0, dir) * invDenom, 0.0, 1.0);
        uint best = uint(clamp(round(t * 15.0), 0.0, 15.0));
        // Local neighbor refinement against exact BC7 4-bit weights
        vec4 cBest = mix(q0, q1, BC7_WEIGHTS4[best]);
        vec4 dBest = px[k] - cBest;
        float errBest = dot(dBest, dBest);
        if (best > 0u)
        {
            vec4 dL = px[k] - mix(q0, q1, BC7_WEIGHTS4[best - 1u]);
            float errL = dot(dL, dL);
            if (errL < errBest) { errBest = errL; best = best - 1u; }
        }
        if (best < 15u)
        {
            vec4 dR = px[k] - mix(q0, q1, BC7_WEIGHTS4[best + 1u]);
            float errR = dot(dR, dR);
            if (errR < errBest) { best = best + 1u; }
        }
        idx[k] = best;
    }

    // Ensure anchor index 0 has MSB == 0 (value 0..7)
    if (idx[0] >= 8u)
    {
        uvec4 tmpE = ep0_7; ep0_7 = ep1_7; ep1_7 = tmpE;
        uint tmpP = p0; p0 = p1; p1 = tmpP;
        for (int k = 0; k < 16; ++k)
        {
            idx[k] = 15u - idx[k];
        }
    }

    uvec4 blk = uvec4(0u);
    putBits(blk,  0u, 7u, 0x40u); // Mode 6
    putBits(blk,  7u, 7u, ep0_7.r);
    putBits(blk, 14u, 7u, ep1_7.r);
    putBits(blk, 21u, 7u, ep0_7.g);
    putBits(blk, 28u, 7u, ep1_7.g);
    putBits(blk, 35u, 7u, ep0_7.b);
    putBits(blk, 42u, 7u, ep1_7.b);
    putBits(blk, 49u, 7u, ep0_7.a);
    putBits(blk, 56u, 7u, ep1_7.a);
    putBits(blk, 63u, 1u, p0);
    putBits(blk, 64u, 1u, p1);
    putBits(blk, 65u, 3u, idx[0]);

    uint bitPos = 68u;
    for (int k = 1; k < 16; ++k)
    {
        putBits(blk, bitPos, 4u, idx[k]);
        bitPos += 4u;
    }

    imageStore(uOutBlocks, blkCoord, blk);
}
)GLSL";

    bool ensureProgram()
    {
        if (sBC7Program != 0)
        {
            return true;
        }
        GLuint cs = glCreateShader(GL_COMPUTE_SHADER);
        if (!cs) return false;
        glShaderSource(cs, 1, &sBC7ComputeSource, nullptr);
        glCompileShader(cs);
        GLint ok = 0;
        glGetShaderiv(cs, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[1024] = {};
            glGetShaderInfoLog(cs, sizeof(log), nullptr, log);
            LL_WARNS("LLBC7Compressor") << "BC7 compute shader compile failed: " << log << LL_ENDL;
            glDeleteShader(cs);
            return false;
        }
        GLuint prog = glCreateProgram();
        glAttachShader(prog, cs);
        glLinkProgram(prog);
        glDeleteShader(cs);
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[1024] = {};
            glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
            LL_WARNS("LLBC7Compressor") << "BC7 compute program link failed: " << log << LL_ENDL;
            glDeleteProgram(prog);
            return false;
        }
        sBC7Program = prog;
        sLocMip = glGetUniformLocation(sBC7Program, "uMipLevel");
        sLocSz  = glGetUniformLocation(sBC7Program, "uMipSize");
        LL_INFOS("LLBC7Compressor") << "Initialized OpenGL 4.3 GPU Compute BC7 Mode-6 encoder." << LL_ENDL;

        if (sHasS3TC && !sBC1Program)
        {
            GLuint cs1 = glCreateShader(GL_COMPUTE_SHADER);
            if (cs1)
            {
                glShaderSource(cs1, 1, &sBC1ComputeSource, nullptr);
                glCompileShader(cs1);
                GLint ok1 = GL_FALSE;
                glGetShaderiv(cs1, GL_COMPILE_STATUS, &ok1);
                if (ok1 == GL_TRUE)
                {
                    GLuint p1 = glCreateProgram();
                    glAttachShader(p1, cs1);
                    glLinkProgram(p1);
                    glDeleteShader(cs1);
                    GLint lok1 = GL_FALSE;
                    glGetProgramiv(p1, GL_LINK_STATUS, &lok1);
                    if (lok1 == GL_TRUE)
                    {
                        sBC1Program = p1;
                        sBC1LocMip = glGetUniformLocation(sBC1Program, "uMipLevel");
                        sBC1LocSz  = glGetUniformLocation(sBC1Program, "uMipSize");
                        LL_INFOS("LLBC7Compressor") << "Initialized OpenGL 4.3 GPU Compute BC1 (DXT1) opaque encoder." << LL_ENDL;
                    }
                    else
                    {
                        char log1[1024] = {};
                        glGetProgramInfoLog(p1, sizeof(log1), nullptr, log1);
                        LL_WARNS("LLBC7Compressor") << "BC1 compute program link failed: " << log1 << LL_ENDL;
                        glDeleteProgram(p1);
                    }
                }
                else
                {
                    char log1[1024] = {};
                    glGetShaderInfoLog(cs1, sizeof(log1), nullptr, log1);
                    LL_WARNS("LLBC7Compressor") << "BC1 compute shader compile failed: " << log1 << LL_ENDL;
                    glDeleteShader(cs1);
                }
            }
        }
        return true;
    }
}

bool LLBC7Compressor::isSupported()
{
    if (sSupportedState >= 0)
    {
        return sSupportedState == 1;
    }

    if (!glDispatchCompute || !glCopyImageSubData || !glBindImageTexture || !glMemoryBarrier || !glTexStorage2D)
    {
        sSupportedState = 0;
        return false;
    }

    bool has_bptc = false;
    sHasS3TC = false;
    GLint num_ext = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &num_ext);
    for (GLint i = 0; i < num_ext; ++i)
    {
        const char* ext = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (!ext) continue;
        if (strcmp(ext, "GL_ARB_texture_compression_bptc") == 0 || strcmp(ext, "GL_EXT_texture_compression_bptc") == 0)
        {
            has_bptc = true;
        }
        else if (strcmp(ext, "GL_EXT_texture_compression_s3tc") == 0)
        {
            sHasS3TC = true;
        }
    }

    if (!has_bptc)
    {
        LL_INFOS("LLBC7Compressor") << "ARB_texture_compression_bptc not supported; GPU BC7 disabled." << LL_ENDL;
        sSupportedState = 0;
        return false;
    }

    sSupportedState = ensureProgram() ? 1 : 0;
    return sSupportedState == 1;
}

bool LLBC7Compressor::compress2D(
    LLGLuint dst_tex_name,
    S32 width,
    S32 height,
    LLGLenum src_format,
    const U8* data_in,
    bool generate_mips,
    S32& out_mip_levels,
    LLGLenum* out_internal_format)
{
    if (!data_in || dst_tex_name == 0 || width < 4 || height < 4
        || (width & (width - 1)) != 0 || (height & (height - 1)) != 0)
    {
        return false;
    }
    if (src_format != GL_RGBA && src_format != GL_RGB)
    {
        return false;
    }
    if (!isSupported())
    {
        return false;
    }

    // Always use BC7 Mode 6 (8-bit endpoints) rather than 5-6-5 BC1 so 3-channel normal/specular maps
    // and smooth gradients never suffer DXT1 quantization or specular shimmering.
    const bool use_bc1 = false;
    const LLGLenum dst_internal_fmt = use_bc1 ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT : GL_COMPRESSED_RGBA_BPTC_UNORM;
    const GLenum scratch_fmt = use_bc1 ? GL_RG32UI : GL_RGBA32UI;
    const S32 bytes_per_block = use_bc1 ? 8 : 16;
    if (out_internal_format)
    {
        *out_internal_format = dst_internal_fmt;
    }

    // Capture shadow GL state without synchronous glGetIntegerv driver round-trips
    const GLuint prev_prog = LLGLSLShader::sCurBoundShader;
    const U32 prev_active_unit = gGL.getCurrentTexUnitIndex();
    LLTexUnit* unit0 = gGL.getTexUnit(0);
    const U32 prev_tex0 = unit0->getCurrTexture();
    unit0->activate();

    // 1. Pick size-keyed immutable ping-pong scratch source texture + ring PBO/output slot
    const U32 slot_idx = (sScratchRingCursor++) & (SCRATCH_RING_SIZE - 1u);
    ScratchOutSlot& out_slot = use_bc1 ? sScratchBC1OutPool[slot_idx] : sScratchOutPool[slot_idx];

    // Compute mip count stopping while both dimensions remain >= 4 (full 4x4 BC7 block alignment)
    // to guarantee valid glCopyImageSubData (RGBA32UI -> BC7) without GL_INVALID_VALUE on 2x2 / 1x1 mips.
    S32 num_mips = 1;
    if (generate_mips)
    {
        S32 tw = width;
        S32 th = height;
        while ((tw >> 1) >= 4 && (th >> 1) >= 4)
        {
            tw >>= 1;
            th >>= 1;
            ++num_mips;
        }
    }
    out_mip_levels = num_mips;

    const U64 size_key = (static_cast<U64>(static_cast<U32>(width)) << 32) | static_cast<U64>(static_cast<U32>(height));
    ScratchSrcBucket& bucket = sScratchSrcBuckets[size_key];
    const U32 ping = (bucket.cursor++) & (SRC_BUCKET_RING - 1u);
    if (bucket.tex[ping] == 0)
    {
        S32 full_mips = 1;
        for (S32 d = std::max(width, height); d > 1; d >>= 1) ++full_mips;
        bucket.levels = full_mips;
        glGenTextures(1, &bucket.tex[ping]);
        glBindTexture(GL_TEXTURE_2D, bucket.tex[ping]);
        glTexStorage2D(GL_TEXTURE_2D, full_mips, GL_RGBA8, width, height);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    else
    {
        glBindTexture(GL_TEXTURE_2D, bucket.tex[ping]);
    }
    const GLuint src_tex = bucket.tex[ping];

    // Stage via orphaned PBO without synchronous glGetIntegerv queries so glTexSubImage2D + glGenerateMipmap run asynchronously
    if (sUploadPBO[slot_idx] == 0)
    {
        glGenBuffers(1, &sUploadPBO[slot_idx]);
    }
    const GLsizeiptr upload_bytes = static_cast<GLsizeiptr>(width) * static_cast<GLsizeiptr>(height)
        * (src_format == GL_RGBA ? 4 : 3);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, sUploadPBO[slot_idx]);
    glBufferData(GL_PIXEL_UNPACK_BUFFER, upload_bytes, nullptr, GL_STREAM_DRAW);
    glBufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, upload_bytes, data_in);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, src_format, GL_UNSIGNED_BYTE, nullptr);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

    if (generate_mips && num_mips > 1)
    {
        glGenerateMipmap(GL_TEXTURE_2D);
    }

    // 2. Ensure ring slot's mipmapped RGBA32UI scratch texture fits all mip levels concurrently
    const S32 req_dim = std::max(width >> 2, height >> 2);
    if (out_slot.tex == 0 || out_slot.dim < req_dim)
    {
        if (out_slot.tex != 0)
        {
            glDeleteTextures(1, &out_slot.tex);
        }
        S32 pow2_dim = std::max(256, out_slot.dim);
        while (pow2_dim < req_dim)
        {
            pow2_dim <<= 1;
        }
        S32 levels = 1;
        for (S32 d = pow2_dim; d > 1; d >>= 1) ++levels;
        out_slot.dim = pow2_dim;
        out_slot.levels = levels;
        glGenTextures(1, &out_slot.tex);
        glBindTexture(GL_TEXTURE_2D, out_slot.tex);
        glTexStorage2D(GL_TEXTURE_2D, levels, scratch_fmt, pow2_dim, pow2_dim);
    }

    // 3. Allocate complete destination BC7/BC1 mipchain before glCopyImageSubData
    glBindTexture(GL_TEXTURE_2D, dst_tex_name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, num_mips - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (num_mips > 1) ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    S32 mw = width;
    S32 mh = height;
    for (S32 mip = 0; mip < num_mips; ++mip)
    {
        const S32 bw = mw >> 2;
        const S32 bh = mh >> 2;
        const GLsizei byte_size = static_cast<GLsizei>(bw * bh * bytes_per_block);
        glCompressedTexImage2D(GL_TEXTURE_2D, mip, dst_internal_fmt, mw, mh, 0, byte_size, nullptr);
        mw >>= 1;
        mh >>= 1;
    }

    // 4. Synchronize prior texture/copy ops. Inside a batch, emit a barrier before reusing
    // scratch ring slots (SRC_BUCKET_RING is the smaller ring) to avoid WAR hazards.
    if (!sInBatch || sBatchUploads >= SRC_BUCKET_RING)
    {
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
        sBatchUploads = 0u;
    }

    glUseProgram(use_bc1 ? sBC1Program : sBC7Program);
    glBindTexture(GL_TEXTURE_2D, src_tex);

    const GLint loc_mip = use_bc1 ? sBC1LocMip : sLocMip;
    const GLint loc_sz  = use_bc1 ? sBC1LocSz  : sLocSz;
    const S32 batched_mips = std::min(num_mips, out_slot.levels);
    mw = width;
    mh = height;
    for (S32 mip = 0; mip < batched_mips; ++mip)
    {
        const S32 bw = mw >> 2;
        const S32 bh = mh >> 2;
        glBindImageTexture(0, out_slot.tex, mip, GL_FALSE, 0, GL_WRITE_ONLY, scratch_fmt);
        glUniform1i(loc_mip, mip);
        glUniform2i(loc_sz, mw, mh);
        glDispatchCompute(static_cast<GLuint>((bw + 7) >> 3), static_cast<GLuint>((bh + 7) >> 3), 1u);
        mw >>= 1;
        mh >>= 1;
    }

    // OpenGL 4.5 §7.12.2: glCopyImageSubData reads via texture-update path after compute imageStore().
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);

    if (gDebugGL)
    {
        while (glGetError() != GL_NO_ERROR) {}
    }

    mw = width;
    mh = height;
    for (S32 mip = 0; mip < batched_mips; ++mip)
    {
        const S32 bw = mw >> 2;
        const S32 bh = mh >> 2;
        glCopyImageSubData(
            out_slot.tex, GL_TEXTURE_2D, mip, 0, 0, 0,
            dst_tex_name, GL_TEXTURE_2D, mip, 0, 0, 0,
            bw, bh, 1);
        mw >>= 1;
        mh >>= 1;
    }

    const GLenum copy_err = gDebugGL ? glGetError() : GL_NO_ERROR;

    // Ensure destination BC7 texture is visible to subsequent sampling and scratch ring is safe for reuse.
    // Inside a batch, defer only GL_TEXTURE_FETCH_BARRIER_BIT until endBatch() (once per frame).
    if (sInBatch)
    {
        sBatchDirty = true;
        ++sBatchUploads;
    }
    else
    {
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    }

    // Restore GL state via tracked shadow state
    glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, scratch_fmt);
    glBindTexture(GL_TEXTURE_2D, prev_tex0);
    if (prev_active_unit != 0)
    {
        gGL.getTexUnit(prev_active_unit)->activate();
    }
    glUseProgram(prev_prog);

    if (copy_err != GL_NO_ERROR)
    {
        sBC7CompressErrors.fetch_add(1, std::memory_order_relaxed);
        sBC7LastGLError.store(static_cast<U32>(copy_err), std::memory_order_relaxed);
        LL_WARNS("LLBC7Compressor") << "compress2D glCopyImageSubData error " << copy_err
                                    << " for " << width << "x" << height << " mips=" << num_mips << LL_ENDL;
        return false;
    }
    sBC7CompressCount.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool LLBC7Compressor::downscaleBC7(
    LLGLuint src_tex_name,
    LLGLuint dst_tex_name,
    S32 src_mip_levels,
    S32 src_mip_start,
    S32 dst_width,
    S32 dst_height,
    bool generate_mips,
    S32& out_dst_mip_levels,
    LLGLenum internal_format)
{
    if (!glCopyImageSubData || src_tex_name == 0 || dst_tex_name == 0
        || src_mip_start <= 0 || src_mip_start >= src_mip_levels
        || dst_width < 4 || dst_height < 4
        || (dst_width & (dst_width - 1)) != 0 || (dst_height & (dst_height - 1)) != 0)
    {
        return false;
    }

    const S32 bytes_per_block = (internal_format == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT) ? 8 : 16;

    S32 dst_mips = 1;
    if (generate_mips)
    {
        S32 tw = dst_width;
        S32 th = dst_height;
        while ((tw >> 1) >= 4 && (th >> 1) >= 4 && (src_mip_start + dst_mips) < src_mip_levels)
        {
            tw >>= 1;
            th >>= 1;
            ++dst_mips;
        }
    }
    out_dst_mip_levels = dst_mips;

    const U32 prev_active_unit = gGL.getCurrentTexUnitIndex();
    LLTexUnit* unit0 = gGL.getTexUnit(0);
    const U32 prev_tex0 = unit0->getCurrTexture();
    unit0->activate();

    glBindTexture(GL_TEXTURE_2D, dst_tex_name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, dst_mips - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (dst_mips > 1) ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    // Pass 1: Allocate ALL destination mip levels first so dst_tex_name is mipmap-complete
    // before any glCopyImageSubData call (OpenGL rejects glCopyImageSubData with GL_INVALID_OPERATION 1282
    // if the destination texture is still incomplete!).
    S32 mw = dst_width;
    S32 mh = dst_height;
    for (S32 mip = 0; mip < dst_mips; ++mip)
    {
        const S32 bw = mw >> 2;
        const S32 bh = mh >> 2;
        const GLsizei byte_size = static_cast<GLsizei>(bw * bh * bytes_per_block);
        glCompressedTexImage2D(GL_TEXTURE_2D, mip, internal_format, mw, mh, 0, byte_size, nullptr);
        mw >>= 1;
        mh >>= 1;
    }

    if (gDebugGL)
    {
        while (glGetError() != GL_NO_ERROR) {}
    }

    // Pass 2: Copy compressed BC7 blocks from src_tex_name into the now-complete dst_tex_name
    mw = dst_width;
    mh = dst_height;
    for (S32 mip = 0; mip < dst_mips; ++mip)
    {
        glCopyImageSubData(
            src_tex_name, GL_TEXTURE_2D, src_mip_start + mip, 0, 0, 0,
            dst_tex_name, GL_TEXTURE_2D, mip, 0, 0, 0,
            mw, mh, 1);
        mw >>= 1;
        mh >>= 1;
    }

    const GLenum copy_err = gDebugGL ? glGetError() : GL_NO_ERROR;

    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    glBindTexture(GL_TEXTURE_2D, prev_tex0);
    if (prev_active_unit != 0)
    {
        gGL.getTexUnit(prev_active_unit)->activate();
    }

    if (copy_err != GL_NO_ERROR)
    {
        sBC7DownscaleErrors.fetch_add(1, std::memory_order_relaxed);
        sBC7LastGLError.store(static_cast<U32>(copy_err), std::memory_order_relaxed);
        LL_WARNS("LLBC7Compressor") << "downscaleBC7 glCopyImageSubData error " << copy_err
                                    << " for " << dst_width << "x" << dst_height
                                    << " src_start=" << src_mip_start << " dst_mips=" << dst_mips << LL_ENDL;
        return false;
    }
    sBC7DownscaleCount.fetch_add(1, std::memory_order_relaxed);
    return true;
}

U64 LLBC7Compressor::getCompressCount()      { return sBC7CompressCount.load(std::memory_order_relaxed); }
U64 LLBC7Compressor::getCompressErrorCount() { return sBC7CompressErrors.load(std::memory_order_relaxed); }
U64 LLBC7Compressor::getDownscaleCount()     { return sBC7DownscaleCount.load(std::memory_order_relaxed); }
U64 LLBC7Compressor::getDownscaleErrorCount(){ return sBC7DownscaleErrors.load(std::memory_order_relaxed); }
U32 LLBC7Compressor::getLastGLError()        { return sBC7LastGLError.load(std::memory_order_relaxed); }

void LLBC7Compressor::beginBatch()
{
    sInBatch = true;
    sBatchDirty = false;
    sBatchUploads = 0u;
}

void LLBC7Compressor::endBatch()
{
    if (!sInBatch)
    {
        return;
    }
    sInBatch = false;
    sBatchUploads = 0u;
    if (sBatchDirty)
    {
        sBatchDirty = false;
        if (glMemoryBarrier)
        {
            glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
        }
    }
}

void LLBC7Compressor::cleanupGL()
{
    sInBatch = false;
    sBatchDirty = false;
    sBatchUploads = 0u;
    if (sBC7Program) { glDeleteProgram(sBC7Program); sBC7Program = 0; }
    if (sBC1Program) { glDeleteProgram(sBC1Program); sBC1Program = 0; }
    sLocMip = -1;
    sLocSz = -1;
    sBC1LocMip = -1;
    sBC1LocSz = -1;
    sHasS3TC = false;
    for (auto& kv : sScratchSrcBuckets)
    {
        for (U32 j = 0; j < SRC_BUCKET_RING; ++j)
        {
            if (kv.second.tex[j]) { glDeleteTextures(1, &kv.second.tex[j]); }
        }
    }
    sScratchSrcBuckets.clear();
    for (U32 i = 0; i < SCRATCH_RING_SIZE; ++i)
    {
        if (sScratchOutPool[i].tex) { glDeleteTextures(1, &sScratchOutPool[i].tex); sScratchOutPool[i] = {}; }
        if (sScratchBC1OutPool[i].tex) { glDeleteTextures(1, &sScratchBC1OutPool[i].tex); sScratchBC1OutPool[i] = {}; }
        if (sUploadPBO[i]) { glDeleteBuffers(1, &sUploadPBO[i]); sUploadPBO[i] = 0; }
    }
    sScratchRingCursor = 0;
    sSupportedState = -1;
}
