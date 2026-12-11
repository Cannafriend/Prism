/**
 * @file llimagegl.cpp
 * @brief Generic GL image handler
 *
 * $LicenseInfo:firstyear=2001&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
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


// TODO: create 2 classes for images w/ and w/o discard levels?

#include "linden_common.h"

#include "llimagegl.h"
#include "llbc7compressor.h"

#include "llerror.h"
#include "llapp.h"
#include "llfasttimer.h"
#include "llimage.h"

#include "llmath.h"
#include "llgl.h"
#include "llglslshader.h"
#include "llrender.h"
#include "llwindow.h"
#include "llframetimer.h"
#include <bit>
#include <memory>
#include <unordered_set>

extern LL_COMMON_API bool on_main_thread();

#if !LL_IMAGEGL_THREAD_CHECK
#define checkActiveThread()
#endif

//----------------------------------------------------------------------------
const F32 MIN_TEXTURE_LIFETIME = 10.f;
const F32 CONVERSION_SCRATCH_BUFFER_GL_VERSION = 3.29f;


U32 LLImageGL::sFrameCount = 0;


// texture memory accounting (for macOS)
static LLMutex sTexMemMutex;
static std::unordered_map<U32, U64> sTextureAllocs;
static U64 sTextureBytes = 0;

// track a texture alloc on the currently bound texture.
// asserts that no currently tracked alloc exists
void LLImageGLMemory::alloc_tex_image(U32 width, U32 height, U32 intformat, U32 count)
{
    U32 texUnit = gGL.getCurrentTexUnitIndex();
    llassert(texUnit == 0); // allocations should always be done on tex unit 0
    U32 texName = gGL.getTexUnit(texUnit)->getCurrTexture();
    U64 size = LLImageGL::dataFormatBytes(intformat, width, height);
    size *= count;

    llassert(size >= 0);

    sTexMemMutex.lock();

    // it is a precondition that no existing allocation exists for this texture
    llassert(sTextureAllocs.find(texName) == sTextureAllocs.end());

    sTextureAllocs[texName] = size;
    sTextureBytes += size;

    sTexMemMutex.unlock();
}

// track texture free on given texName
void LLImageGLMemory::free_tex_image(U32 texName)
{
    sTexMemMutex.lock();
    auto iter = sTextureAllocs.find(texName);
    if (iter != sTextureAllocs.end()) // sometimes a texName will be "freed" before allocated (e.g. first call to setManualImage for a given texName)
    {
        llassert(iter->second <= sTextureBytes); // sTextureBytes MUST NOT go below zero

        sTextureBytes -= iter->second;

        sTextureAllocs.erase(iter);
    }

    sTexMemMutex.unlock();
}

// track texture free on given texNames
void LLImageGLMemory::free_tex_images(U32 count, const U32* texNames)
{
    for (U32 i = 0; i < count; ++i)
    {
        free_tex_image(texNames[i]);
    }
}

// track texture free on currently bound texture
void LLImageGLMemory::free_cur_tex_image()
{
    U32 texUnit = gGL.getCurrentTexUnitIndex();
    llassert(texUnit == 0); // frees should always be done on tex unit 0
    U32 texName = gGL.getTexUnit(texUnit)->getCurrTexture();
    free_tex_image(texName);
}

using namespace LLImageGLMemory;

// static
U64 LLImageGL::getTextureBytesAllocated()
{
    return sTextureBytes;
}

//statics

U32 LLImageGL::sUniqueCount             = 0;
U32 LLImageGL::sBindCount               = 0;
std::atomic<U32> LLImageGL::sTextureMutateGen{ 1 };
S32 LLImageGL::sCount                   = 0;

F32 LLImageGL::sLastFrameTime           = 0.f;
LLImageGL* LLImageGL::sDefaultGLTexture = nullptr ;
bool LLImageGL::sCompressTextures = false;
bool LLImageGL::sCompressTexturesBC7 = true;
std::unordered_set<LLImageGL*> LLImageGL::sImageList;


bool LLImageGLThread::sEnabledTextures = false;
bool LLImageGLThread::sEnabledMedia = false;

//****************************************************************************************************
//The below for texture auditing use only
//****************************************************************************************************
//-----------------------
//debug use
S32 LLImageGL::sCurTexSizeBar = -1 ;
S32 LLImageGL::sMaxCategories = 1 ;

//optimization for when we don't need to calculate mIsMask
bool LLImageGL::sSkipAnalyzeAlpha;
U32  LLImageGL::sScratchPBO = 0;
U32  LLImageGL::sScratchPBOSize = 0;
U32* LLImageGL::sManualScratch = nullptr;


//------------------------
//****************************************************************************************************
//End for texture auditing use only
//****************************************************************************************************

//**************************************************************************************
//below are functions for debug use
//do not delete them even though they are not currently being used.

void LLImageGL::checkTexSize(bool forced) const
{
    if ((forced || gDebugGL) && mTarget == GL_TEXTURE_2D)
    {
        {
            //check viewport
            GLint vp[4] ;
            glGetIntegerv(GL_VIEWPORT, vp) ;
            llcallstacks << "viewport: " << vp[0] << " : " << vp[1] << " : " << vp[2] << " : " << vp[3] << llcallstacksendl ;
        }

        GLint texname;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texname);
        bool error = false;
        if (texname != mTexName)
        {
            LL_INFOS() << "Bound: " << texname << " Should bind: " << mTexName << " Default: " << LLImageGL::sDefaultGLTexture->getTexName() << LL_ENDL;

            error = true;
            if (gDebugSession)
            {
                gFailLog << "Invalid texture bound!" << std::endl;
            }
            else
            {
                LL_ERRS() << "Invalid texture bound!" << LL_ENDL;
            }
        }
        stop_glerror() ;
        LLGLint x = 0, y = 0 ;
        glGetTexLevelParameteriv(mTarget, 0, GL_TEXTURE_WIDTH, (GLint*)&x);
        glGetTexLevelParameteriv(mTarget, 0, GL_TEXTURE_HEIGHT, (GLint*)&y) ;
        stop_glerror() ;
        llcallstacks << "w: " << x << " h: " << y << llcallstacksendl ;

        if(!x || !y)
        {
            return ;
        }
        if(x != (mWidth >> mCurrentDiscardLevel) || y != (mHeight >> mCurrentDiscardLevel))
        {
            error = true;
            if (gDebugSession)
            {
                gFailLog << "wrong texture size and discard level!" <<
                    mWidth << " Height: " << mHeight << " Current Level: " << (S32)mCurrentDiscardLevel << std::endl;
            }
            else
            {
                LL_ERRS() << "wrong texture size and discard level: width: " <<
                    mWidth << " Height: " << mHeight << " Current Level: " << (S32)mCurrentDiscardLevel << LL_ENDL ;
            }
        }

        if (error)
        {
            ll_fail("LLImageGL::checkTexSize failed.");
        }
    }
}
//end of debug functions
//**************************************************************************************

//----------------------------------------------------------------------------

//static
void LLImageGL::initClass(LLWindow* window, S32 num_catagories, bool skip_analyze_alpha /* = false */, bool thread_texture_loads /* = false */, bool thread_media_updates /* = false */)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    sSkipAnalyzeAlpha = skip_analyze_alpha;

    if (sScratchPBO == 0)
    {
        glGenBuffers(1, &sScratchPBO);
    }

    if (thread_texture_loads || thread_media_updates)
    {
        LLImageGLThread::createInstance(window);
        LLImageGLThread::sEnabledTextures = gGLManager.mGLVersion > 3.95f ? thread_texture_loads : false;
        LLImageGLThread::sEnabledMedia = gGLManager.mGLVersion > 3.95f ? thread_media_updates : false;
    }
}

void LLImageGL::allocateConversionBuffer()
{
    if (gGLManager.mGLVersion < CONVERSION_SCRATCH_BUFFER_GL_VERSION)
    {
        try
        {
            sManualScratch = new U32[MAX_IMAGE_AREA];
        }
        catch (std::bad_alloc&)
        {
            LLError::LLUserWarningMsg::showOutOfMemory();
            LL_ERRS() << "Failed to allocate sManualScratch" << LL_ENDL;
        }
    }
}

constexpr U32 BINDLESS_FREE_RING = 8u; // 7-frame GPU-safe deferred non-residency & texture deletion ring
static std::vector<U32> sFreeList[BINDLESS_FREE_RING];
static std::vector<U64> sBindlessFreeList[BINDLESS_FREE_RING];

//static
void LLImageGL::cleanupClass()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    const bool exiting = LLApp::isExiting();
    for (U32 i = 0; i < BINDLESS_FREE_RING; ++i)
    {
        if (!sBindlessFreeList[i].empty())
        {
            if (!exiting && glMakeTextureHandleNonResidentARB && gGLManager.mInited)
            {
                for (U64 handle : sBindlessFreeList[i])
                {
                    glMakeTextureHandleNonResidentARB(handle);
                }
            }
            sBindlessFreeList[i].clear();
        }
    }
    LLImageGLThread::deleteSingleton();
    if (sScratchPBO != 0)
    {
        if (!exiting)
        {
            glDeleteBuffers(1, &sScratchPBO);
        }
        sScratchPBO = 0;
        sScratchPBOSize = 0;
    }

    delete[] sManualScratch;
    sManualScratch = nullptr;
}

namespace
{
    struct GLFormatDesc
    {
        S32 format;
        S32 bits;
        S32 components;
        S32 min_block_dim;
    };

    constexpr GLFormatDesc kGLFormatTable[] = {
        { GL_COMPRESSED_RED,                        8,  1, 1 },
        { GL_COMPRESSED_RG,                         16, 2, 1 },
        { GL_COMPRESSED_RGB,                        24, 3, 1 },
        { GL_COMPRESSED_SRGB,                       32, 3, 1 },
        { GL_COMPRESSED_RGBA,                       32, 4, 1 },
        { GL_COMPRESSED_SRGB_ALPHA,                 32, 4, 1 },
        { GL_COMPRESSED_LUMINANCE,                  8,  1, 1 },
        { GL_COMPRESSED_LUMINANCE_ALPHA,            16, 2, 1 },
        { GL_COMPRESSED_ALPHA,                      8,  1, 1 },
        { GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,         4,  3, 4 },
        { GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT,   4,  3, 4 },
        { GL_COMPRESSED_RGBA_S3TC_DXT3_EXT,         8,  4, 4 },
        { GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT,   8,  4, 4 },
        { GL_COMPRESSED_RGBA_S3TC_DXT5_EXT,         8,  4, 4 },
        { GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT,   8,  4, 4 },
        { GL_COMPRESSED_RGBA_BPTC_UNORM,            8,  4, 4 },
        { GL_LUMINANCE,                             8,  1, 1 },
        { GL_LUMINANCE8,                            8,  1, 1 },
        { GL_ALPHA,                                 8,  1, 1 },
        { GL_ALPHA8,                                8,  1, 1 },
        { GL_RED,                                   8,  1, 1 },
        { GL_R8,                                    8,  1, 1 },
        { GL_COLOR_INDEX,                           8,  1, 1 },
        { GL_LUMINANCE_ALPHA,                       16, 2, 1 },
        { GL_LUMINANCE8_ALPHA8,                     16, 2, 1 },
        { GL_RG,                                    16, 2, 1 },
        { GL_RG8,                                   16, 2, 1 },
        { GL_RGB,                                   24, 3, 1 },
        { GL_SRGB,                                  24, 3, 1 },
        { GL_RGB8,                                  24, 3, 1 },
        { GL_SRGB8,                                 24, 3, 1 },
        { GL_R11F_G11F_B10F,                        32, 3, 1 },
        { GL_RGBA,                                  32, 4, 1 },
        { GL_RGBA8,                                 32, 4, 1 },
        { GL_SRGB8_ALPHA8,                          32, 4, 1 },
        { GL_RGB10_A2,                              32, 4, 1 },
        { GL_SRGB_ALPHA,                            32, 4, 1 },
        { GL_BGRA,                                  32, 4, 1 },
        { GL_DEPTH_COMPONENT,                       24, 1, 1 },
        { GL_DEPTH_COMPONENT24,                     24, 1, 1 },
        { GL_RGBA16,                                64, 4, 1 },
        { GL_R16F,                                  16, 1, 1 },
        { GL_RG16F,                                 32, 2, 1 },
        { GL_RGB16F,                                48, 3, 1 },
        { GL_RGBA16F,                               64, 4, 1 },
        { GL_R32F,                                  32, 1, 1 },
        { GL_RG32F,                                 64, 2, 1 },
        { GL_RGB32F,                                96, 3, 1 },
        { GL_RGBA32F,                               128, 4, 1 }
    };

    const GLFormatDesc* findGLFormatDesc(S32 dataformat)
    {
        for (const GLFormatDesc& entry : kGLFormatTable)
        {
            if (entry.format == dataformat)
            {
                return &entry;
            }
        }
        return nullptr;
    }

    struct CompressedFormatMap
    {
        S32 uncompressed;
        S32 compressed;
    };

    constexpr CompressedFormatMap kCompressedFormatTable[] = {
        { GL_RED,               GL_COMPRESSED_RED },
        { GL_R8,                GL_COMPRESSED_RED },
        { GL_RG,                GL_COMPRESSED_RG },
        { GL_RG8,               GL_COMPRESSED_RG },
        { GL_RGB,               GL_COMPRESSED_RGB },
        { GL_RGB8,              GL_COMPRESSED_RGB },
        { GL_SRGB,              GL_COMPRESSED_SRGB },
        { GL_SRGB8,             GL_COMPRESSED_SRGB },
        { GL_RGBA,              GL_COMPRESSED_RGBA },
        { GL_RGBA8,             GL_COMPRESSED_RGBA },
        { GL_SRGB_ALPHA,        GL_COMPRESSED_SRGB_ALPHA },
        { GL_SRGB8_ALPHA8,      GL_COMPRESSED_SRGB_ALPHA },
        { GL_LUMINANCE,         GL_COMPRESSED_LUMINANCE },
        { GL_LUMINANCE8,        GL_COMPRESSED_LUMINANCE },
        { GL_LUMINANCE_ALPHA,   GL_COMPRESSED_LUMINANCE_ALPHA },
        { GL_LUMINANCE8_ALPHA8, GL_COMPRESSED_LUMINANCE_ALPHA },
        { GL_ALPHA,             GL_COMPRESSED_ALPHA },
        { GL_ALPHA8,            GL_COMPRESSED_ALPHA }
    };

    S32 selectCompressedInternalFormat(S32 intformat)
    {
        for (const CompressedFormatMap& entry : kCompressedFormatTable)
        {
            if (entry.uncompressed == intformat)
            {
                return entry.compressed;
            }
        }
        LL_WARNS() << "Could not compress format: " << std::hex << intformat << std::dec << LL_ENDL;
        return intformat;
    }

    S32 calcMipLevelCount(S32 width, S32 height)
    {
        S32 dim = llmax(width, height);
        S32 levels = 1;
        while (dim > 1)
        {
            dim >>= 1;
            ++levels;
        }
        return levels;
    }

    class PixelStoreSwapGuard
    {
    public:
        explicit PixelStoreSwapGuard(bool swap_bytes)
            : mSwapBytes(swap_bytes)
        {
            if (mSwapBytes)
            {
                glPixelStorei(GL_UNPACK_SWAP_BYTES, 1);
                stop_glerror();
            }
        }

        ~PixelStoreSwapGuard()
        {
            if (mSwapBytes)
            {
                glPixelStorei(GL_UNPACK_SWAP_BYTES, 0);
                stop_glerror();
            }
        }

        PixelStoreSwapGuard(const PixelStoreSwapGuard&) = delete;
        PixelStoreSwapGuard& operator=(const PixelStoreSwapGuard&) = delete;

    private:
        bool mSwapBytes;
    };

    class TexUnitUnbindGuard
    {
    public:
        explicit TexUnitUnbindGuard(LLTexUnit::eTextureType bind_target)
            : mBindTarget(bind_target)
        {
        }

        ~TexUnitUnbindGuard()
        {
            gGL.getTexUnit(0)->unbind(mBindTarget);
        }

        TexUnitUnbindGuard(const TexUnitUnbindGuard&) = delete;
        TexUnitUnbindGuard& operator=(const TexUnitUnbindGuard&) = delete;

    private:
        LLTexUnit::eTextureType mBindTarget;
    };

    bool isBC7SizeValid(S32 w, S32 h, S32 min_dim)
    {
        return w >= min_dim && h >= min_dim && (w & 3) == 0 && (h & 3) == 0;
    }

    bool isBC7FormatEligible(
        LLGLuint dst_tex,
        bool allow_compression,
        LLGLenum target,
        bool swap_bytes,
        LLGLenum primary_fmt,
        LLGLenum fmt_type)
    {
        if (!LLImageGL::sCompressTexturesBC7 || !on_main_thread() || dst_tex == 0 || !allow_compression)
        {
            return false;
        }
        if (target != GL_TEXTURE_2D || swap_bytes || fmt_type != GL_UNSIGNED_BYTE)
        {
            return false;
        }
        return primary_fmt == GL_RGBA || primary_fmt == GL_RGB;
    }

    LLGLenum resolveCoreProfilePixelFormat(LLGLenum format)
    {
        if (!LLRender::sGLCoreProfile)
        {
            return format;
        }
        switch (format)
        {
        case GL_ALPHA:
        case GL_LUMINANCE:
            return GL_RED;
        case GL_LUMINANCE_ALPHA:
            return GL_RG;
        default:
            return format;
        }
    }

    LLGLint resolveCoreProfileInternalFormat(LLGLint intformat)
    {
        if (!LLRender::sGLCoreProfile)
        {
            return intformat;
        }
        switch (intformat)
        {
        case GL_ALPHA:
        case GL_ALPHA8:
        case GL_LUMINANCE:
        case GL_LUMINANCE8:
            return GL_R8;
        case GL_LUMINANCE_ALPHA:
        case GL_LUMINANCE8_ALPHA8:
            return GL_RG8;
        default:
            return intformat;
        }
    }

    void applyCoreProfileSwizzle(U32 target, U32& pixformat, S32& intformat)
    {
        const GLenum param_target =
            (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z)
                ? GL_TEXTURE_CUBE_MAP
                : target;

        switch (pixformat)
        {
        case GL_ALPHA:
        {
            const GLint mask[] = { GL_ZERO, GL_ZERO, GL_ZERO, GL_RED };
            glTexParameteriv(param_target, GL_TEXTURE_SWIZZLE_RGBA, mask);
            pixformat = GL_RED;
            intformat = GL_R8;
            break;
        }
        case GL_LUMINANCE:
        {
            const GLint mask[] = { GL_RED, GL_RED, GL_RED, GL_ONE };
            glTexParameteriv(param_target, GL_TEXTURE_SWIZZLE_RGBA, mask);
            pixformat = GL_RED;
            intformat = GL_R8;
            break;
        }
        case GL_LUMINANCE_ALPHA:
        {
            const GLint mask[] = { GL_RED, GL_RED, GL_RED, GL_GREEN };
            glTexParameteriv(param_target, GL_TEXTURE_SWIZZLE_RGBA, mask);
            pixformat = GL_RG;
            intformat = GL_RG8;
            break;
        }
        default:
            break;
        }
    }

    void expandLegacyPixelsToRGBA(U32* scratch, U32 pixel_count, U32 pixformat, const U8* src)
    {
        if (pixformat == GL_ALPHA)
        {
            for (U32 i = 0; i < pixel_count; ++i)
            {
                U8* pix = reinterpret_cast<U8*>(&scratch[i]);
                pix[0] = pix[1] = pix[2] = 0;
                pix[3] = src[i];
            }
        }
        else if (pixformat == GL_LUMINANCE_ALPHA)
        {
            for (U32 i = 0; i < pixel_count; ++i)
            {
                const U8 lum = src[i * 2];
                U8* pix = reinterpret_cast<U8*>(&scratch[i]);
                pix[0] = pix[1] = pix[2] = lum;
                pix[3] = src[i * 2 + 1];
            }
        }
        else // GL_LUMINANCE
        {
            for (U32 i = 0; i < pixel_count; ++i)
            {
                const U8 lum = src[i];
                U8* pix = reinterpret_cast<U8*>(&scratch[i]);
                pix[0] = pix[1] = pix[2] = lum;
                pix[3] = 255;
            }
        }
    }

    bool convertLegacyPixelsToScratch(
        U32* scratch,
        S32 width,
        S32 height,
        U32& pixformat,
        S32& intformat,
        U32 pixtype,
        const void*& pixels)
    {
        if (pixtype != GL_UNSIGNED_BYTE)
        {
            return true;
        }
        if (pixformat != GL_ALPHA && pixformat != GL_LUMINANCE_ALPHA && pixformat != GL_LUMINANCE)
        {
            return true;
        }

        if (pixels != nullptr)
        {
            if (width <= 0 || height <= 0)
            {
                LL_WARNS() << "Invalid legacy conversion dimensions: " << width << "x" << height << LL_ENDL;
                return false;
            }
            const U64 pixel_count_64 = static_cast<U64>(width) * static_cast<U64>(height);
            if (scratch == nullptr || pixel_count_64 > static_cast<U64>(MAX_IMAGE_AREA))
            {
                LL_WARNS() << "Cannot convert legacy format " << std::hex << pixformat << std::dec
                           << " for " << width << "x" << height
                           << " (scratch buffer unavailable or exceeds MAX_IMAGE_AREA)" << LL_ENDL;
                return false;
            }

            expandLegacyPixelsToRGBA(scratch, static_cast<U32>(pixel_count_64), pixformat, static_cast<const U8*>(pixels));
            pixels = scratch;
        }

        intformat = (pixformat == GL_LUMINANCE) ? GL_RGB8 : GL_RGBA8;
        pixformat = GL_RGBA;
        return true;
    }

    void resolveScaleDownFormats(U32 target, bool apply_swizzle, U32& pix_fmt, S32& int_fmt)
    {
        if (!LLRender::sGLCoreProfile)
        {
            return;
        }
        if (apply_swizzle && gGLManager.mGLVersion >= CONVERSION_SCRATCH_BUFFER_GL_VERSION)
        {
            applyCoreProfileSwizzle(target, pix_fmt, int_fmt);
        }
        else
        {
            pix_fmt = resolveCoreProfilePixelFormat(pix_fmt);
            int_fmt = resolveCoreProfileInternalFormat(int_fmt);
        }
    }
} // anonymous namespace


//static
S32 LLImageGL::dataFormatBits(S32 dataformat)
{
    const GLFormatDesc* desc = findGLFormatDesc(dataformat);
    if (!desc)
    {
        LL_ERRS() << "LLImageGL::Unknown format: " << std::hex << dataformat << std::dec << LL_ENDL;
        return 0;
    }
    return desc->bits;
}

//static
S64 LLImageGL::dataFormatBytes(S32 dataformat, S32 width, S32 height)
{
    const GLFormatDesc* desc = findGLFormatDesc(dataformat);
    if (!desc)
    {
        LL_ERRS() << "LLImageGL::Unknown format: " << std::hex << dataformat << std::dec << LL_ENDL;
        return 0;
    }
    if (desc->min_block_dim > 1)
    {
        if (width < desc->min_block_dim) width = desc->min_block_dim;
        if (height < desc->min_block_dim) height = desc->min_block_dim;
    }
    S64 bytes = ((static_cast<S64>(width) * static_cast<S64>(height) * static_cast<S64>(desc->bits) + 7) >> 3);
    S64 aligned = (bytes + 3) & ~3;
    return aligned;
}

//static
S32 LLImageGL::dataFormatComponents(S32 dataformat)
{
    const GLFormatDesc* desc = findGLFormatDesc(dataformat);
    if (!desc)
    {
        LL_ERRS() << "LLImageGL::Unknown format: " << std::hex << dataformat << std::dec << LL_ENDL;
        return 0;
    }
    return desc->components;
}

//----------------------------------------------------------------------------

// static
void LLImageGL::updateStats(F32 current_time)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    sLastFrameTime = current_time;
}

//----------------------------------------------------------------------------

static std::vector<std::pair<U32, GLuint>> sBindlessSamplers;

static U32 compute_bindless_sampler_key(
    bool has_mips,
    LLTexUnit::eTextureAddressMode addr_mode,
    LLTexUnit::eTextureFilterOptions filter_opt,
    F32& out_aniso)
{
    F32 aniso = 1.f;
    if (gGLManager.mHasAnisotropic && filter_opt == LLTexUnit::TFO_ANISOTROPIC && LLRender::sAnisotropicFilteringLevel > 1.f)
    {
        aniso = llclamp(LLRender::sAnisotropicFilteringLevel, 1.f, gGLManager.mMaxAnisotropy);
    }
    out_aniso = aniso;
    const U32 aniso_i = static_cast<U32>(aniso + 0.5f);
    return (has_mips ? 1u : 0u)
        | (static_cast<U32>(addr_mode) << 1)
        | (static_cast<U32>(filter_opt) << 4)
        | (aniso_i << 8);
}

static GLuint get_or_create_bindless_sampler(
    U32 key,
    bool has_mips,
    LLTexUnit::eTextureAddressMode addr_mode,
    LLTexUnit::eTextureFilterOptions filter_opt,
    F32 aniso)
{
    for (const auto& entry : sBindlessSamplers)
    {
        if (entry.first == key)
        {
            return entry.second;
        }
    }
    if (!glGenSamplers || !glSamplerParameteri || !glSamplerParameterf)
    {
        return 0;
    }

    GLuint sampler = 0;
    glGenSamplers(1, &sampler);
    if (sampler == 0)
    {
        return 0;
    }

    GLint wrap = GL_REPEAT;
    if (addr_mode == LLTexUnit::TAM_MIRROR)
    {
        wrap = GL_MIRRORED_REPEAT;
    }
    else if (addr_mode == LLTexUnit::TAM_CLAMP)
    {
        wrap = GL_CLAMP_TO_EDGE;
    }
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, wrap);
    glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, wrap);

    const GLint mag_filter = (filter_opt == LLTexUnit::TFO_POINT) ? GL_NEAREST : GL_LINEAR;
    GLint min_filter = GL_LINEAR;
    if (filter_opt >= LLTexUnit::TFO_TRILINEAR && has_mips)
    {
        min_filter = GL_LINEAR_MIPMAP_LINEAR;
    }
    else if (filter_opt >= LLTexUnit::TFO_BILINEAR)
    {
        min_filter = has_mips ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR;
    }
    else
    {
        min_filter = has_mips ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST;
    }
    glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, mag_filter);
    glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, min_filter);

    if (gGLManager.mHasAnisotropic)
    {
        glSamplerParameterf(sampler, GL_TEXTURE_MAX_ANISOTROPY, aniso);
    }

    sBindlessSamplers.emplace_back(key, sampler);
    return sampler;
}

//static
void LLImageGL::destroyGL()
{
    LLBC7Compressor::cleanupGL();
    if (!LLApp::isExiting())
    {
        for (LLImageGL* glimage : sImageList)
        {
            if (glimage)
            {
                glimage->releaseBindlessHandle();
            }
        }
        if (glDeleteSamplers && !sBindlessSamplers.empty())
        {
            for (const auto& entry : sBindlessSamplers)
            {
                glDeleteSamplers(1, &entry.second);
            }
        }
    }
    sBindlessSamplers.clear();
    for (S32 stage = 0; stage < gGLManager.mNumTextureImageUnits; stage++)
    {
        gGL.getTexUnit(stage)->unbind(LLTexUnit::TT_TEXTURE);
    }
}

//static
void LLImageGL::dirtyTexOptions()
{
    for (auto& glimage : sImageList)
    {
        if (glimage->mBindlessHandle == 0)
        {
            glimage->mTexOptionsDirty = true;
        }
        stop_glerror();
    }

}
//----------------------------------------------------------------------------

//for server side use only.
//static
bool LLImageGL::create(LLPointer<LLImageGL>& dest, bool usemipmaps)
{
    dest = new LLImageGL(usemipmaps);
    return true;
}

//for server side use only.
bool LLImageGL::create(LLPointer<LLImageGL>& dest, U32 width, U32 height, U8 components, bool usemipmaps)
{
    dest = new LLImageGL(width, height, components, usemipmaps);
    return true;
}

//for server side use only.
bool LLImageGL::create(LLPointer<LLImageGL>& dest, const LLImageRaw* imageraw, bool usemipmaps)
{
    dest = new LLImageGL(imageraw, usemipmaps);
    return true;
}

//----------------------------------------------------------------------------

LLImageGL::LLImageGL(bool usemipmaps/* = true*/, bool allow_compression/* = true*/)
:   mSaveData(nullptr), mExternalTexture(false)
{
    init(usemipmaps, allow_compression);
    setSize(0, 0, 0);
    sImageList.insert(this);
    sCount++;
}

LLImageGL::LLImageGL(U32 width, U32 height, U8 components, bool usemipmaps/* = true*/, bool allow_compression/* = true*/)
:   mSaveData(nullptr), mExternalTexture(false)
{
    llassert( components <= 4 );
    init(usemipmaps, allow_compression);
    setSize(width, height, components);
    sImageList.insert(this);
    sCount++;
}

LLImageGL::LLImageGL(const LLImageRaw* imageraw, bool usemipmaps/* = true*/, bool allow_compression/* = true*/)
:   mSaveData(nullptr), mExternalTexture(false)
{
    init(usemipmaps, allow_compression);
    setSize(0, 0, 0);
    sImageList.insert(this);
    sCount++;

    createGLTexture(0, imageraw);
}

LLImageGL::LLImageGL(
    LLGLuint texName,
    U32 components,
    LLGLenum target,
    LLGLint  formatInternal,
    LLGLenum formatPrimary,
    LLGLenum formatType,
    LLTexUnit::eTextureAddressMode addressMode)
:   mSaveData(nullptr),
    mExternalTexture(true)
{
    init(false, true);
    mTexName = texName;
    mTarget = target;
    mComponents = static_cast<S8>(components);
    mAddressMode = addressMode;
    mFormatType = formatType;
    mFormatInternal = formatInternal;
    mFormatPrimary = formatPrimary;
}


LLImageGL::~LLImageGL()
{
    if (!mExternalTexture && gGLManager.mInited)
    {
        LLImageGL::cleanup();
        sImageList.erase(this);
        freePickMask();
        sCount--;
    }
    else if (mExternalTexture)
    {
        if (gGLManager.mInited)
        {
            releaseBindlessHandle();
        }
        freePickMask();
    }
}

void LLImageGL::init(bool usemipmaps, bool allow_compression)
{
#if LL_IMAGEGL_THREAD_CHECK
    mActiveThread = LLThread::currentID();
#endif

    // keep these members in the same order as declared in llimagehl.h
    // so that it is obvious by visual inspection if we forgot to
    // init a field.

    mTextureMemory = S64Bytes(0);
    mLastBindTime = 0.f;

    mPickMask = nullptr;
    mPickMaskWidth = 0;
    mPickMaskHeight = 0;
    mUseMipMaps = usemipmaps;
    mHasExplicitFormat = false;

    mIsMask = false;
    mNeedsAlphaAndPickMask = true ;
    mAlphaAnalysisSerial = 0;
    mAlphaStride = 0 ;
    mAlphaOffset = 0 ;

    mGLTextureCreated = false ;
    mTexName = 0;
    mWidth = 0;
    mHeight = 0;
    mCurrentDiscardLevel = -1;

    mAllowCompression = allow_compression;

    mTarget = GL_TEXTURE_2D;
    mBindTarget = LLTexUnit::TT_TEXTURE;
    mHasMipMaps = false;
    mMipLevels = -1;

    mIsResident = 0;

    mComponents = 0;
    mMaxDiscardLevel = MAX_DISCARD_LEVEL;

    mTexOptionsDirty = true;
    mAddressMode = LLTexUnit::TAM_WRAP;
    mFilterOption = LLTexUnit::TFO_ANISOTROPIC;

    mFormatInternal = -1;
    mFormatPrimary = (LLGLenum) 0;
    mFormatType = GL_UNSIGNED_BYTE;
    mFormatSwapBytes = false;

#ifdef DEBUG_MISS
    mMissed = false;
#endif

    mCategory = -1;

    // Sometimes we have to post work for the main thread.
    mMainQueue = LL::WorkQueue::getInstance("mainloop");
}

void LLImageGL::cleanup()
{
    if (!gGLManager.mIsDisabled)
    {
        destroyGLTexture();
    }
    freePickMask();

    mSaveData = nullptr; // deletes data
}

//----------------------------------------------------------------------------

//this function is used to check the size of a texture image.
//so dim should be a positive number
static bool check_power_of_two(S32 dim)
{
    if(dim < 0)
    {
        return false ;
    }
    if(!dim)//0 is a power-of-two number
    {
        return true ;
    }
    return !(dim & (dim - 1)) ;
}

//static
bool LLImageGL::checkSize(S32 width, S32 height)
{
    return check_power_of_two(width) && check_power_of_two(height);
}

bool LLImageGL::setSize(S32 width, S32 height, S32 ncomponents, S32 discard_level)
{
    if (width != mWidth || height != mHeight || ncomponents != mComponents)
    {
        // Check if dimensions are a power of two!
        if (!checkSize(width, height))
        {
            LL_WARNS() << llformat("Texture has non power of two dimension: %dx%d",width,height) << LL_ENDL;
            return false;
        }

        mWidth = width;
        mHeight = height;
        mComponents = ncomponents;
        if (ncomponents > 0)
        {
            mMaxDiscardLevel = 0;
            while (width > 1 && height > 1 && mMaxDiscardLevel < MAX_DISCARD_LEVEL)
            {
                mMaxDiscardLevel++;
                width >>= 1;
                height >>= 1;
            }

            if(discard_level > 0)
            {
                mMaxDiscardLevel = llmax(mMaxDiscardLevel, (S8)discard_level);
                // <FS:minerjr> [FIRE-35361] RenderMaxTextureResolution caps texture resolution lower than intended
                // 2K textures could set the mMaxDiscardLevel above MAX_DISCARD_LEVEL, which would
                // cause them to not be down-scaled so they would get stuck at 0 discard all the time.
                mMaxDiscardLevel = llmin(mMaxDiscardLevel, (S8)MAX_DISCARD_LEVEL);
                // </FS:minerjr> [FIRE-35361]
            }
        }
        else
        {
            mMaxDiscardLevel = MAX_DISCARD_LEVEL;
        }
    }

    return true;
}

//----------------------------------------------------------------------------

// virtual
void LLImageGL::dump()
{
    LL_INFOS() << "mMaxDiscardLevel " << S32(mMaxDiscardLevel)
            << " mLastBindTime " << mLastBindTime
            << " mTarget " << S32(mTarget)
            << " mBindTarget " << S32(mBindTarget)
            << " mUseMipMaps " << S32(mUseMipMaps)
            << " mHasMipMaps " << S32(mHasMipMaps)
            << " mCurrentDiscardLevel " << S32(mCurrentDiscardLevel)
            << " mFormatInternal " << S32(mFormatInternal)
            << " mFormatPrimary " << S32(mFormatPrimary)
            << " mFormatType " << S32(mFormatType)
            << " mFormatSwapBytes " << S32(mFormatSwapBytes)
            << " mHasExplicitFormat " << S32(mHasExplicitFormat)
#if DEBUG_MISS
            << " mMissed " << mMissed
#endif
            << LL_ENDL;

    LL_INFOS() << " mTextureMemory " << mTextureMemory
            << " mTexNames " << mTexName
            << " mIsResident " << S32(mIsResident)
            << LL_ENDL;
}

//----------------------------------------------------------------------------
void LLImageGL::forceUpdateBindStats(void) const
{
    mLastBindTime = sLastFrameTime;
}

bool LLImageGL::updateBindStats() const
{
    if (mTexName != 0)
    {
#ifdef DEBUG_MISS
        mMissed = ! getIsResident(true);
#endif
        sBindCount++;
        if (mLastBindTime != sLastFrameTime)
        {
            // we haven't accounted for this texture yet this frame
            sUniqueCount++;
            mLastBindTime = sLastFrameTime;

            return true ;
        }
    }
    return false ;
}

F32 LLImageGL::getTimePassedSinceLastBound()
{
    return sLastFrameTime - mLastBindTime ;
}

void LLImageGL::setExplicitFormat( LLGLint internal_format, LLGLenum primary_format, LLGLenum type_format, bool swap_bytes )
{
    // Note: must be called before createTexture()
    // Note: it's up to the caller to ensure that the format matches the number of components.
    mHasExplicitFormat = true;
    mFormatInternal = internal_format;
    mFormatPrimary = primary_format;
    if(type_format == 0)
        mFormatType = GL_UNSIGNED_BYTE;
    else
        mFormatType = type_format;
    mFormatSwapBytes = swap_bytes;

    calcAlphaChannelOffsetAndStride() ;
}

//----------------------------------------------------------------------------

void LLImageGL::setImage(const LLImageRaw* imageraw)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    llassert((imageraw->getWidth() == getWidth(mCurrentDiscardLevel)) &&
             (imageraw->getHeight() == getHeight(mCurrentDiscardLevel)) &&
             (imageraw->getComponents() == getComponents()));
    const U8* rawdata = imageraw->getData();
    setImage(rawdata, false);
}

void LLImageGL::releaseBindlessHandle()
{
    if (mBindlessHandle != 0)
    {
        deferReleaseBindlessHandle(mBindlessHandle);
        mBindlessHandle = 0;
        mBindlessTexName = 0;
        mBindlessSamplerKey = 0xFFFFFFFFu;
    }
}

void LLImageGL::releaseBindlessAndDeleteOldTex(LLGLuint new_tex, bool free_accounting, bool mark_options_dirty)
{
    const LLGLuint old_tex = mTexName;
    if (old_tex != 0 && old_tex != new_tex)
    {
        releaseBindlessHandle();
        if (free_accounting)
        {
            free_tex_image(old_tex);
        }
        LLImageGL::deleteTextures(1, &old_tex);
    }
    mTexName = new_tex;
    if (mark_options_dirty)
    {
        mTexOptionsDirty = true;
    }
    sTextureMutateGen.fetch_add(1, std::memory_order_relaxed);
}

bool LLImageGL::swapBindlessTexNameForMutation(bool rebind_unit0, S32* usename_io)
{
    if (mBindlessHandle == 0 || !on_main_thread())
    {
        return true;
    }
    if (usename_io != nullptr && *usename_io != 0 && static_cast<LLGLuint>(*usename_io) != mTexName)
    {
        return true;
    }

    // Immutable bindless textures cannot have storage re-specified in-place; swap to a fresh texture name
    LLGLuint new_tex = 0;
    LLImageGL::generateTextures(1, &new_tex);
    if (new_tex == 0)
    {
        return false;
    }

    releaseBindlessAndDeleteOldTex(new_tex, true, true);
    if (usename_io != nullptr && *usename_io != 0)
    {
        *usename_io = static_cast<S32>(new_tex);
    }
    if (rebind_unit0)
    {
        gGL.getTexUnit(0)->bindManual(mBindTarget, mTexName);
    }
    return true;
}

bool LLImageGL::tryCompressBC7(LLGLuint dst_tex, S32 w, S32 h, const U8* data_in, bool generate_mips, S32 min_dim)
{
    if (isBC7FormatEligible(dst_tex, mAllowCompression, mTarget, mFormatSwapBytes, mFormatPrimary, mFormatType)
        && isBC7SizeValid(w, h, min_dim))
    {
        S32 comp_mips = 1;
        LLGLenum comp_fmt = GL_COMPRESSED_RGBA_BPTC_UNORM;
        if (LLBC7Compressor::compress2D(dst_tex, w, h, mFormatPrimary, data_in, generate_mips, comp_mips, &comp_fmt))
        {
            free_cur_tex_image();
            mFormatInternal = comp_fmt;
            mMipLevels = comp_mips;
            alloc_tex_image(w, h, comp_fmt, 1);
            analyzeAlpha(data_in, w, h);
            updatePickMask(w, h, data_in);
            return true;
        }
    }

    if (mFormatInternal == GL_COMPRESSED_RGBA_BPTC_UNORM || mFormatInternal == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT)
    {
        mFormatInternal = (mComponents == 4) ? GL_RGBA8 : GL_RGB8;
    }
    return false;
}

void LLImageGL::uploadUncompressedLevel(S32 gl_level, S32 w, S32 h, LLGLenum pixtype, const U8* data, bool do_alpha, bool do_pick)
{
    PixelStoreSwapGuard swap_guard(mFormatSwapBytes);
    LLImageGL::setManualImage(mTarget, gl_level, mFormatInternal, w, h, mFormatPrimary, pixtype, data, mAllowCompression);
    if (do_alpha)
    {
        analyzeAlpha(data, w, h);
    }
    stop_glerror();
    if (do_pick)
    {
        updatePickMask(w, h, data);
    }
}

void LLImageGL::uploadProvidedMips(const U8* data_in, bool is_compressed, LLGLuint dst_tex)
{
    const S32 base_w = getWidth(mCurrentDiscardLevel);
    const S32 base_h = getHeight(mCurrentDiscardLevel);
    if (!is_compressed && tryCompressBC7(dst_tex, base_w, base_h, data_in, mHasMipMaps, 64))
    {
        return;
    }

    // NOTE: data_in points to largest image; smaller images
    // are stored BEFORE the largest image
    mMipLevels = mMaxDiscardLevel - mCurrentDiscardLevel + 1;
    for (S32 d = mCurrentDiscardLevel; d <= mMaxDiscardLevel; ++d)
    {
        const S32 w = getWidth(d);
        const S32 h = getHeight(d);
        const S32 gl_level = d - mCurrentDiscardLevel;

        if (d > mCurrentDiscardLevel)
        {
            data_in -= dataFormatBytes(mFormatPrimary, w, h); // see above comment
        }
        if (is_compressed)
        {
            const GLsizei tex_size = static_cast<GLsizei>(dataFormatBytes(mFormatPrimary, w, h));
            glCompressedTexImage2D(mTarget, gl_level, mFormatPrimary, w, h, 0, tex_size, data_in);
            stop_glerror();
        }
        else
        {
            uploadUncompressedLevel(gl_level, w, h, mFormatType, data_in, gl_level == 0, true);
            stop_glerror();
        }
        stop_glerror();
    }
}

bool LLImageGL::uploadGeneratedMipsCPU(const U8* data_in, S32 width, S32 height)
{
    // Create mips by hand
    // ~4x faster than gluBuild2DMipmaps
    const S32 nummips = mMaxDiscardLevel - mCurrentDiscardLevel + 1;
    S32 w = width;
    S32 h = height;
    std::unique_ptr<U8[]> prev_owned;
    const U8* prev_mip_data = nullptr;
#ifdef SHOW_ASSERT
    S32 cur_mip_size = 0;
#endif
    mMipLevels = nummips;

    for (S32 m = 0; m < nummips; ++m)
    {
        std::unique_ptr<U8[]> cur_owned;
        const U8* cur_mip_data = nullptr;
        if (m == 0)
        {
            cur_mip_data = data_in;
#ifdef SHOW_ASSERT
            cur_mip_size = width * height * mComponents;
#endif
        }
        else
        {
            const S32 bytes = w * h * mComponents;
#ifdef SHOW_ASSERT
            llassert(prev_mip_data);
            llassert(cur_mip_size == bytes * 4);
#endif
            cur_owned.reset(new (std::nothrow) U8[bytes]);
            if (!cur_owned)
            {
                stop_glerror();
                mGLTextureCreated = false;
                return false;
            }
            LLImageBase::generateMip(prev_mip_data, cur_owned.get(), w, h, mComponents);
            cur_mip_data = cur_owned.get();
#ifdef SHOW_ASSERT
            cur_mip_size = bytes;
#endif
        }

        llassert(w > 0 && h > 0 && cur_mip_data);
        uploadUncompressedLevel(m, w, h, mFormatType, cur_mip_data, m == 0, m == 0);

        prev_owned = std::move(cur_owned);
        prev_mip_data = cur_mip_data;
        w >>= 1;
        h >>= 1;
    }

    return true;
}

bool LLImageGL::uploadMipmappedData(const U8* data_in, bool data_hasmips, bool is_compressed, S32 usename)
{
    const LLGLuint dst_tex = (usename != 0) ? static_cast<LLGLuint>(usename) : mTexName;
    if (data_hasmips)
    {
        uploadProvidedMips(data_in, is_compressed, dst_tex);
        return true;
    }

    if (is_compressed)
    {
        LL_ERRS() << "Compressed Image has mipmaps but data does not (can not auto generate compressed mips)" << LL_ENDL;
        return false;
    }

    const S32 w = getWidth(mCurrentDiscardLevel);
    const S32 h = getHeight(mCurrentDiscardLevel);
    if (tryCompressBC7(dst_tex, w, h, data_in, mHasMipMaps, 64))
    {
        stop_glerror();
        return true;
    }

    if (mAutoGenMips)
    {
        stop_glerror();
        mMipLevels = calcMipLevelCount(w, h);
        uploadUncompressedLevel(0, w, h, mFormatType, data_in, true, true);
        {
            LL_PROFILE_GPU_ZONE("generate mip map");
            glGenerateMipmap(mTarget);
        }
        stop_glerror();
        return true;
    }

    return uploadGeneratedMipsCPU(data_in, w, h);
}

void LLImageGL::uploadSingleLevelData(const U8* data_in, bool is_compressed, S32 usename)
{
    mMipLevels = 1;
    const S32 w = getWidth();
    const S32 h = getHeight();
    if (is_compressed)
    {
        const GLsizei tex_size = static_cast<GLsizei>(dataFormatBytes(mFormatPrimary, w, h));
        glCompressedTexImage2D(mTarget, 0, mFormatPrimary, w, h, 0, tex_size, data_in);
        stop_glerror();
        return;
    }

    const LLGLuint dst_tex = (usename != 0) ? static_cast<LLGLuint>(usename) : mTexName;
    if (!tryCompressBC7(dst_tex, w, h, data_in, false, 128))
    {
        uploadUncompressedLevel(0, w, h, mFormatType, data_in, true, true);
    }
}

bool LLImageGL::setImage(const U8* data_in, bool data_hasmips /* = false */, S32 usename /* = 0 */)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;

    if (!swapBindlessTexNameForMutation(false, &usename))
    {
        mGLTextureCreated = false;
        return false;
    }

    const bool is_compressed = isCompressed();

    if (mUseMipMaps)
    {
        //set has mip maps to true before binding image so tex parameters get set properly
        gGL.getTexUnit(0)->unbind(mBindTarget);

        mHasMipMaps = true;
        mTexOptionsDirty = true;
        setFilteringOption(LLTexUnit::TFO_ANISOTROPIC);
    }
    else
    {
        mHasMipMaps = false;
    }

    gGL.getTexUnit(0)->bind(this, false, false, usename);

    if (data_in == nullptr)
    {
        mMipLevels = 1;
        LLImageGL::setManualImage(mTarget, 0, mFormatInternal, getWidth(), getHeight(),
            mFormatPrimary, mFormatType, nullptr, mAllowCompression);
    }
    else if (mUseMipMaps)
    {
        if (!uploadMipmappedData(data_in, data_hasmips, is_compressed, usename))
        {
            return false;
        }
    }
    else
    {
        uploadSingleLevelData(data_in, is_compressed, usename);
    }
    stop_glerror();
    mGLTextureCreated = true;
    return true;
}

U32 type_width_from_pixtype(U32 pixtype)
{
    U32 type_width = 0;
    switch (pixtype)
    {
    case GL_UNSIGNED_BYTE:
    case GL_BYTE:
    case GL_UNSIGNED_INT_8_8_8_8_REV:
        type_width = 1;
        break;
    case GL_UNSIGNED_SHORT:
    case GL_SHORT:
        type_width = 2;
        break;
    case GL_UNSIGNED_INT:
    case GL_INT:
    case GL_FLOAT:
        type_width = 4;
        break;
    default:
        LL_ERRS() << "Unknown type: " << pixtype << LL_ENDL;
    }
    return type_width;
}

bool should_stagger_image_set(bool compressed)
{
#if LL_MESA_HEADLESS
    return false;
#elif LL_LINUX
    return !compressed && on_main_thread() && gGLManager.mIsNVIDIA;
#elif LL_DARWIN
    return !compressed && on_main_thread() && gGLManager.mIsAMD;
#else
    // glTexSubImage2D doesn't work with compressed textures on select tested Nvidia GPUs on Windows 10 -Cosmic,2023-03-08
    // Setting media textures off-thread seems faster when not using sub_image_lines (Nvidia/Windows 10) -Cosmic,2023-03-31
    return !compressed && on_main_thread() && !gGLManager.mIsIntel;
#endif
}

// Equivalent to calling glSetSubImage2D(target, miplevel, x_offset, y_offset, width, height, pixformat, pixtype, src), assuming the total width of the image is data_width
// However, instead there are multiple calls to glSetSubImage2D on smaller slices of the image
void sub_image_lines(U32 target, S32 miplevel, S32 x_offset, S32 y_offset, S32 width, S32 height, U32 pixformat, U32 pixtype, const U8* src, S32 data_width)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;

    LL_PROFILE_ZONE_NUM(width);
    LL_PROFILE_ZONE_NUM(height);

    U32 components = LLImageGL::dataFormatComponents(pixformat);
    U32 type_width = type_width_from_pixtype(pixtype);

    const U32 line_width = data_width * components * type_width;
    const U32 y_offset_end = y_offset + height;

    if (width == data_width && height % 32 == 0)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("subimage - batched lines");

        // full width, batch multiple lines at a time
        // set batch size based on width
        U32 batch_size = 32;

        if (width > 1024)
        {
            batch_size = 8;
        }
        else if (width > 512)
        {
            batch_size = 16;
        }

        // full width texture, do 32 lines at a time
        for (U32 y_pos = y_offset; y_pos < y_offset_end; y_pos += batch_size)
        {
            // If this keeps crashing, pass down data_size, looks like it is using
            // imageraw->getData(); for data, but goes way over allocated size limit
            glTexSubImage2D(target, miplevel, x_offset, y_pos, width, batch_size, pixformat, pixtype, src);
            src += line_width * batch_size;
        }
    }
    else
    {
        // partial width or strange height
        for (U32 y_pos = y_offset; y_pos < y_offset_end; y_pos += 1)
        {
            // If this keeps crashing, pass down data_size, looks like it is using
            // imageraw->getData(); for data, but goes way over allocated size limit
            glTexSubImage2D(target, miplevel, x_offset, y_pos, width, 1, pixformat, pixtype, src);
            src += line_width;
        }
    }
}

bool LLImageGL::setSubImage(const U8* datap, S32 data_width, S32 data_height, S32 x_pos, S32 y_pos, S32 width, S32 height, bool force_fast_update /* = false */, LLGLuint use_name)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    if (!width || !height)
    {
        return true;
    }
    LLGLuint tex_name = use_name != 0 ? use_name : mTexName;
    if (0 == tex_name)
    {
        // *TODO: Re-enable warning?  Ran into thread locking issues? DK 2011-02-18
        //LL_WARNS() << "Setting subimage on image without GL texture" << LL_ENDL;
        return false;
    }
    if (datap == nullptr)
    {
        // *TODO: Re-enable warning?  Ran into thread locking issues? DK 2011-02-18
        //LL_WARNS() << "Setting subimage on image with NULL datap" << LL_ENDL;
        return false;
    }

    // HACK: allow the caller to explicitly force the fast path (i.e. using glTexSubImage2D here instead of calling setImage) even when updating the full texture.
    if (!force_fast_update && x_pos == 0 && y_pos == 0 && width == getWidth() && height == getHeight() && data_width == width && data_height == height)
    {
        return setImage(datap, false, tex_name);
    }
    else
    {
        if (mUseMipMaps)
        {
            dump();
            LL_ERRS() << "setSubImage called with mipmapped image (not supported)" << LL_ENDL;
        }
        llassert_always(mCurrentDiscardLevel == 0);
        llassert_always(x_pos >= 0 && y_pos >= 0);

        if (((x_pos + width) > getWidth()) ||
            (y_pos + height) > getHeight())
        {
            dump();
            LL_ERRS() << "Subimage not wholly in target image!"
                   << " x_pos " << x_pos
                   << " y_pos " << y_pos
                   << " width " << width
                   << " height " << height
                   << " getWidth() " << getWidth()
                   << " getHeight() " << getHeight()
                   << LL_ENDL;
        }

        if ((x_pos + width) > data_width ||
            (y_pos + height) > data_height)
        {
            dump();
            LL_ERRS() << "Subimage not wholly in source image!"
                   << " x_pos " << x_pos
                   << " y_pos " << y_pos
                   << " width " << width
                   << " height " << height
                   << " source_width " << data_width
                   << " source_height " << data_height
                   << LL_ENDL;
        }


        glPixelStorei(GL_UNPACK_ROW_LENGTH, data_width);
        stop_glerror();

        {
            PixelStoreSwapGuard swap_guard(mFormatSwapBytes);

            const U8* sub_datap = datap + (y_pos * data_width + x_pos) * getComponents();
            // Update the GL texture
            bool res = gGL.getTexUnit(0)->bindManual(mBindTarget, tex_name);
            if (!res) LL_ERRS() << "LLImageGL::setSubImage(): bindTexture failed" << LL_ENDL;
            stop_glerror();

            const bool use_sub_image = should_stagger_image_set(isCompressed());
            if (!use_sub_image)
            {
                // *TODO: Why does this work here, in setSubImage, but not in
                // setManualImage? Maybe because it only gets called with the
                // dimensions of the full image?  Or because the image is never
                // compressed?
                glTexSubImage2D(mTarget, 0, x_pos, y_pos, width, height, mFormatPrimary, mFormatType, sub_datap);
            }
            else
            {
                sub_image_lines(mTarget, 0, x_pos, y_pos, width, height, mFormatPrimary, mFormatType, sub_datap, data_width);
            }
            gGL.getTexUnit(0)->disable();
            stop_glerror();
        }

        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        stop_glerror();
        mGLTextureCreated = true;
    }
    return true;
}

bool LLImageGL::setSubImage(const LLImageRaw* imageraw, S32 x_pos, S32 y_pos, S32 width, S32 height, bool force_fast_update /* = false */, LLGLuint use_name)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    return setSubImage(imageraw->getData(), imageraw->getWidth(), imageraw->getHeight(), x_pos, y_pos, width, height, force_fast_update, use_name);
}

// Copy sub image from frame buffer
bool LLImageGL::setSubImageFromFrameBuffer(S32 fb_x, S32 fb_y, S32 x_pos, S32 y_pos, S32 width, S32 height)
{
    if (gGL.getTexUnit(0)->bind(this, false, true))
    {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, fb_x, fb_y, x_pos, y_pos, width, height);
        mGLTextureCreated = true;
        stop_glerror();
        return true;
    }
    else
    {
        return false;
    }
}

// static
void LLImageGL::generateTextures(S32 numTextures, U32 *textures)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    static constexpr U32 pool_size = 1024;
    static thread_local U32 name_pool[pool_size]; // pool of texture names
    static thread_local U32 name_count = 0; // number of available names in the pool

    if (name_count == 0)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("iglgt - reup pool");
        // pool is emtpy, refill it
        glGenTextures(pool_size, name_pool);
        name_count = pool_size;
    }

    if ((U32)numTextures <= name_count)
    {
        //copy teture names off the end of the pool
        memcpy(textures, name_pool + name_count - numTextures, sizeof(U32) * numTextures);
        name_count -= numTextures;
    }
    else
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("iglgt - pool miss");
        glGenTextures(numTextures, textures);
    }
}

// static
void LLImageGL::deferReleaseBindlessHandle(U64 handle)
{
    if (handle != 0 && gGLManager.mInited)
    {
        const U32 idx = sFrameCount & (BINDLESS_FREE_RING - 1u);
        sBindlessFreeList[idx].push_back(handle);
    }
}

// static
void LLImageGL::updateClass()
{
    sFrameCount++;

    // Retire bindless handles and delete textures 7 full frames after release so no in-flight GPU
    // command references them, and strictly make handles non-resident BEFORE glDeleteTextures so
    // NVIDIA's TIC descriptor slot cannot be recycled while a stale handle sits in sBindlessFreeList.
    const U32 retire_idx = (sFrameCount + 1u) & (BINDLESS_FREE_RING - 1u);
    if (!sBindlessFreeList[retire_idx].empty())
    {
        if (!LLApp::isExiting() && glMakeTextureHandleNonResidentARB)
        {
            for (U64 handle : sBindlessFreeList[retire_idx])
            {
                if (!glIsTextureHandleResidentARB || glIsTextureHandleResidentARB(handle))
                {
                    glMakeTextureHandleNonResidentARB(handle);
                }
            }
        }
        sBindlessFreeList[retire_idx].resize(0);
    }

    if (!sFreeList[retire_idx].empty())
    {
        free_tex_images((GLsizei)sFreeList[retire_idx].size(), sFreeList[retire_idx].data());
        if (!LLApp::isExiting())
        {
            glDeleteTextures((GLsizei)sFreeList[retire_idx].size(), sFreeList[retire_idx].data());
        }
        sFreeList[retire_idx].resize(0);
    }
}

U64 LLImageGL::getBindlessHandle()
{
    if (!gGLManager.mHasBindlessTexture || mTexName == 0 || mBindTarget != LLTexUnit::TT_TEXTURE)
    {
        return 0;
    }

    F32 aniso = 1.f;
    const bool use_sampler_obj = (glGetTextureSamplerHandleARB != nullptr && glGenSamplers != nullptr);
    const U32 sampler_key = use_sampler_obj
        ? compute_bindless_sampler_key(mHasMipMaps, mAddressMode, mFilterOption, aniso)
        : 0u;

    if (mBindlessHandle != 0 && mBindlessTexName == mTexName && (!use_sampler_obj || mBindlessSamplerKey == sampler_key))
    {
        mLastBindTime = sLastFrameTime;
        return mBindlessHandle;
    }
    if (mBindlessHandle != 0)
    {
        releaseBindlessHandle();
    }

    // Flush texture-object parameters BEFORE creating any bindless handle (sampler-object or
    // texture-only), since GL_ARB_bindless_texture permanently freezes the texture object's state
    // and later non-bindless binds would otherwise attempt glTexParameter on an immutable texture.
    if (mTexOptionsDirty)
    {
        gGL.getTexUnit(0)->bindManual(mBindTarget, mTexName);
        gGL.getTexUnit(0)->setHasMipMaps(mHasMipMaps);
        gGL.getTexUnit(0)->setTextureAddressMode(mAddressMode);
        gGL.getTexUnit(0)->setTextureFilteringOption(mFilterOption);
        mTexOptionsDirty = false;
    }

    U64 handle = 0;
    if (use_sampler_obj)
    {
        const GLuint sampler = get_or_create_bindless_sampler(sampler_key, mHasMipMaps, mAddressMode, mFilterOption, aniso);
        if (sampler != 0)
        {
            handle = glGetTextureSamplerHandleARB(mTexName, sampler);
        }
    }
    if (handle == 0)
    {
        handle = glGetTextureHandleARB(mTexName);
    }

    if (handle != 0)
    {
        // Cancel any pending deferred retirement of this exact (texture, sampler) handle so
        // rapid sampler-state toggling cannot make the active handle non-resident 7 frames later.
        for (U32 ring = 0; ring < BINDLESS_FREE_RING; ++ring)
        {
            auto& slot = sBindlessFreeList[ring];
            for (size_t i = slot.size(); i > 0; --i)
            {
                if (slot[i - 1] == handle)
                {
                    slot[i - 1] = slot.back();
                    slot.pop_back();
                }
            }
        }
        // Always verify residency before returning the handle (never short-circuit on pending-release
        // cancellation, in case the driver recycled a 64-bit descriptor handle in non-resident state).
        if (!glIsTextureHandleResidentARB || !glIsTextureHandleResidentARB(handle))
        {
            glMakeTextureHandleResidentARB(handle);
        }
        mBindlessHandle = handle;
        mBindlessTexName = mTexName;
        mBindlessSamplerKey = sampler_key;
        mLastBindTime = sLastFrameTime;
    }
    return handle;
}

// static
void LLImageGL::deleteTextures(S32 numTextures, const U32 *textures)
{
    if (gGLManager.mInited)
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
        const U32 idx = sFrameCount & (BINDLESS_FREE_RING - 1u);
        for (S32 i = 0; i < numTextures; ++i)
        {
            sFreeList[idx].push_back(textures[i]);
        }
    }
}

// static
void LLImageGL::setManualImage(U32 target, S32 miplevel, S32 intformat, S32 width, S32 height, U32 pixformat, U32 pixtype, const void* pixels, bool allow_compression)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    if (LLRender::sGLCoreProfile)
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
        if (gGLManager.mGLVersion >= CONVERSION_SCRATCH_BUFFER_GL_VERSION)
        {
            applyCoreProfileSwizzle(target, pixformat, intformat);
        }
        else if (!convertLegacyPixelsToScratch(sManualScratch, width, height, pixformat, intformat, pixtype, pixels))
        {
            return;
        }
    }

    const bool compress = LLImageGL::sCompressTextures && allow_compression;
    if (compress)
    {
        intformat = selectCompressedInternalFormat(intformat);
    }

    stop_glerror();
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("glTexImage2D");
        LL_PROFILE_ZONE_NUM(width);
        LL_PROFILE_ZONE_NUM(height);

        if (miplevel == 0)
        {
            free_cur_tex_image();
        }
        const bool use_sub_image = should_stagger_image_set(compress);
        if (!use_sub_image)
        {
            LL_PROFILE_ZONE_NAMED("glTexImage2D alloc + copy");
            glTexImage2D(target, miplevel, intformat, width, height, 0, pixformat, pixtype, pixels);
        }
        else
        {
            // break up calls to a manageable size for the GL command buffer
            {
                LL_PROFILE_ZONE_NAMED("glTexImage2D alloc");
                glTexImage2D(target, miplevel, intformat, width, height, 0, pixformat, pixtype, nullptr);
            }

            const U8* src = static_cast<const U8*>(pixels);
            if (src)
            {
                LL_PROFILE_ZONE_NAMED("glTexImage2D copy");
                sub_image_lines(target, miplevel, 0, 0, width, height, pixformat, pixtype, src, width);
            }
        }
        if (miplevel == 0)
        {
            alloc_tex_image(width, height, intformat, 1);
        }
    }
    stop_glerror();
}

//create an empty GL texture: just create a texture name
//the texture is assiciate with some image by calling glTexImage outside LLImageGL
bool LLImageGL::createGLTexture()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    checkActiveThread();

    if (gGLManager.mIsDisabled)
    {
        LL_WARNS() << "Trying to create a texture while GL is disabled!" << LL_ENDL;
        return false;
    }

    mGLTextureCreated = false ; //do not save this texture when gl is destroyed.

    llassert(gGLManager.mInited);
    stop_glerror();

    if (mTexName != 0)
    {
        releaseBindlessAndDeleteOldTex(0, false, false);
    }


    LLImageGL::generateTextures(1, &mTexName);
    stop_glerror();
    if (!mTexName)
    {
        LL_WARNS() << "LLImageGL::createGLTexture failed to make an empty texture" << LL_ENDL;
        return false;
    }

    return true ;
}

bool LLImageGL::createGLTexture(S32 discard_level, const LLImageRaw* imageraw, S32 usename/*=0*/, bool to_create, S32 category, bool defer_copy, LLGLuint* tex_name)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    checkActiveThread();

    if (gGLManager.mIsDisabled)
    {
        LL_WARNS() << "Trying to create a texture while GL is disabled!" << LL_ENDL;
        return false;
    }

    llassert(gGLManager.mInited);
    stop_glerror();

    if (!imageraw || imageraw->isBufferInvalid())
    {
        LL_WARNS() << "Trying to create a texture from invalid image data" << LL_ENDL;
        mGLTextureCreated = false;
        return false;
    }

    if (discard_level < 0)
    {
        llassert(mCurrentDiscardLevel >= 0);
        discard_level = mCurrentDiscardLevel;
    }
    discard_level = llmin(discard_level, MAX_DISCARD_LEVEL);

    // Actual image width/height = raw image width/height * 2^discard_level
    S32 raw_w = imageraw->getWidth() ;
    S32 raw_h = imageraw->getHeight() ;

    S32 w = raw_w << discard_level;
    S32 h = raw_h << discard_level;

    // setSize may call destroyGLTexture if the size does not match
    if (!setSize(w, h, imageraw->getComponents(), discard_level))
    {
        LL_WARNS() << "Trying to create a texture with incorrect dimensions!" << LL_ENDL;
        mGLTextureCreated = false;
        return false;
    }

    if (mHasExplicitFormat &&
        ((mFormatPrimary == GL_RGBA && mComponents < 4) ||
         (mFormatPrimary == GL_RGB  && mComponents < 3)))

    {
        LL_WARNS()  << "Incorrect format: " << std::hex << mFormatPrimary << " components: " << (U32)mComponents <<  LL_ENDL;
        mHasExplicitFormat = false;
    }

    if( !mHasExplicitFormat )
    {
        switch (mComponents)
        {
        case 1:
            // Use luminance alpha (for fonts)
            mFormatInternal = GL_LUMINANCE8;
            mFormatPrimary = GL_LUMINANCE;
            mFormatType = GL_UNSIGNED_BYTE;
            break;
        case 2:
            // Use luminance alpha (for fonts)
            mFormatInternal = GL_LUMINANCE8_ALPHA8;
            mFormatPrimary = GL_LUMINANCE_ALPHA;
            mFormatType = GL_UNSIGNED_BYTE;
            break;
        case 3:
            mFormatInternal = GL_RGB8;
            mFormatPrimary = GL_RGB;
            mFormatType = GL_UNSIGNED_BYTE;
            break;
        case 4:
            mFormatInternal = GL_RGBA8;
            mFormatPrimary = GL_RGBA;
            mFormatType = GL_UNSIGNED_BYTE;
            break;
        default:
            LL_ERRS() << "Bad number of components for texture: " << (U32)getComponents() << LL_ENDL;
        }

        calcAlphaChannelOffsetAndStride() ;
    }

    if(!to_create) //not create a gl texture
    {
        destroyGLTexture();
        mCurrentDiscardLevel = discard_level;
        mLastBindTime = sLastFrameTime;
        mGLTextureCreated = false;
        return true ;
    }

    setCategory(category);
    const U8* rawdata = imageraw->getData();
    return createGLTexture(discard_level, rawdata, false, usename, defer_copy, tex_name);
}

bool LLImageGL::createGLTexture(S32 discard_level, const U8* data_in, bool data_hasmips, S32 usename, bool defer_copy, LLGLuint* tex_name)
// Call with void data, vmem is allocated but unitialized
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    LL_PROFILE_GPU_ZONE("createGLTexture");
    checkActiveThread();

    bool main_thread = on_main_thread();

    if (defer_copy)
    {
        data_in = nullptr;
    }
    else
    {
        llassert(data_in);
    }

    stop_glerror();

    if (discard_level < 0)
    {
        llassert(mCurrentDiscardLevel >= 0);
        discard_level = mCurrentDiscardLevel;
    }
    discard_level = llclamp(discard_level, 0, (S32)mMaxDiscardLevel);
    discard_level = llmin(discard_level, MAX_DISCARD_LEVEL);

    if (main_thread // <--- always force creation of new_texname when not on main thread ...
        && !defer_copy // <--- ... or defer copy is set
        && mBindlessHandle == 0 // <--- never mutate storage of an immutable bindless texture in-place
        && mTexName != 0 && discard_level == mCurrentDiscardLevel)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("cglt - early setImage");
        // This will only be true if the size has not changed
        if (tex_name != nullptr)
        {
            *tex_name = mTexName;
        }
        return setImage(data_in, data_hasmips);
    }

    GLuint new_texname = 0;
    if (usename != 0)
    {
        llassert(main_thread);
        new_texname = usename;
    }
    else
    {
        LLImageGL::generateTextures(1, &new_texname);
        if (new_texname == 0)
        {
            return false;
        }
        {
            gGL.getTexUnit(0)->bind(this, false, false, new_texname);
            glTexParameteri(LLTexUnit::getInternalType(mBindTarget), GL_TEXTURE_BASE_LEVEL, 0);
            glTexParameteri(LLTexUnit::getInternalType(mBindTarget), GL_TEXTURE_MAX_LEVEL, mMaxDiscardLevel - discard_level);
        }
    }

    if (tex_name != nullptr)
    {
        *tex_name = new_texname;
    }

    if (mUseMipMaps)
    {
        mAutoGenMips = true;
    }

    const S8 old_discard_level = mCurrentDiscardLevel;
    mCurrentDiscardLevel = discard_level;

    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("cglt - late setImage");
        const bool usename_was_current = (usename != 0 && static_cast<LLGLuint>(usename) == mTexName);
        if (!setImage(data_in, data_hasmips, new_texname))
        {
            gGL.getTexUnit(0)->unbind(mBindTarget);
            if (usename == 0 && new_texname != 0)
            {
                free_tex_image(new_texname);
                if (main_thread)
                {
                    LLImageGL::deleteTextures(1, &new_texname);
                }
                else
                {
                    glDeleteTextures(1, &new_texname);
                }
                if (tex_name != nullptr)
                {
                    *tex_name = 0;
                }
            }
            mCurrentDiscardLevel = old_discard_level;
            return false;
        }
        // If setImage() swapped an immutable bindless mTexName to a fresh texture name,
        // keep new_texname in sync so releaseBindlessAndDeleteOldTex() below doesn't delete it.
        if (usename_was_current && main_thread && mTexName != 0 && mTexName != new_texname)
        {
            new_texname = mTexName;
            if (tex_name != nullptr)
            {
                *tex_name = new_texname;
            }
        }
    }

    // Set texture options to our defaults.
    gGL.getTexUnit(0)->setHasMipMaps(mHasMipMaps);
    gGL.getTexUnit(0)->setTextureAddressMode(mAddressMode);
    gGL.getTexUnit(0)->setTextureFilteringOption(mFilterOption);

    // things will break if we don't unbind after creation
    gGL.getTexUnit(0)->unbind(mBindTarget);

    //if we're on the image loading thread, be sure to delete old_texname and update mTexName on the main thread
    if (!defer_copy)
    {
        if (!main_thread)
        {
            syncToMainThread(new_texname);
        }
        else
        {
            //not on background thread, immediately set mTexName
            releaseBindlessAndDeleteOldTex(new_texname, false, false);
        }
    }


    mTextureMemory = (S64Bytes)getMipBytes(mCurrentDiscardLevel);

    // mark this as bound at this point, so we don't throw it out immediately
    mLastBindTime = sLastFrameTime;

    checkActiveThread();
    return true;
}

void LLImageGL::syncToMainThread(LLGLuint new_tex_name)
{
    LL_PROFILE_ZONE_SCOPED;
    llassert(!on_main_thread());

    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("cglt - sync");
        if (gGLManager.mIsNVIDIA)
        {
            // wait for texture upload to finish before notifying main thread
            // upload is complete
            auto sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            glFlush();
            if (sync != nullptr)
            {
                glClientWaitSync(sync, 0, GL_TIMEOUT_IGNORED);
                glDeleteSync(sync);
            }
        }
        else
        {
            // post a sync to the main thread (will execute before tex name swap lambda below)
            // glFlush calls here are partly superstitious and partly backed by observation
            // on AMD hardware
            glFlush();
            auto sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            glFlush();
            if (sync != nullptr)
            {
                const bool sync_posted = LL::WorkQueue::postMaybe(
                    mMainQueue,
                    [=]()
                    {
                        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("cglt - wait sync");
                        {
                            LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("glWaitSync");
                            glWaitSync(sync, 0, GL_TIMEOUT_IGNORED);
                        }
                        {
                            LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("glDeleteSync");
                            glDeleteSync(sync);
                        }
                    });
                if (!sync_posted)
                {
                    glDeleteSync(sync);
                }
            }
        }
    }

    ref();
    const bool swap_posted = LL::WorkQueue::postMaybe(
        mMainQueue,
        [=, this]()
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("cglt - delete callback");
            syncTexName(new_tex_name);
            unref();
        });
    if (!swap_posted)
    {
        if (new_tex_name != 0 && new_tex_name != mTexName)
        {
            free_tex_image(new_tex_name);
            glDeleteTextures(1, &new_tex_name);
        }
        unref();
    }

    LL_PROFILER_GPU_COLLECT;
}


void LLImageGL::syncTexName(LLGLuint texname)
{
    if (texname != 0)
    {
        releaseBindlessAndDeleteOldTex(texname, false, false);
    }
}

bool LLImageGL::readBackRaw(S32 discard_level, LLImageRaw* imageraw, bool compressed_ok) const
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;

    if (discard_level < 0)
    {
        discard_level = mCurrentDiscardLevel;
    }

    if (mTexName == 0 || discard_level < mCurrentDiscardLevel || discard_level > mMaxDiscardLevel )
    {
        return false;
    }

    S32 gl_discard = discard_level - mCurrentDiscardLevel;

    //explicitly unbind texture
    gGL.getTexUnit(0)->unbind(mBindTarget);
    llverify(gGL.getTexUnit(0)->bindManual(mBindTarget, mTexName));
    TexUnitUnbindGuard unbind_guard(mBindTarget);

    LLGLint glwidth = 0;
    glGetTexLevelParameteriv(mTarget, gl_discard, GL_TEXTURE_WIDTH, (GLint*)&glwidth);
    if (glwidth == 0)
    {
        // No mip data smaller than current discard level
        return false;
    }

    S32 width = getWidth(discard_level);
    S32 height = getHeight(discard_level);
    S32 ncomponents = getComponents();
    if (ncomponents == 0)
    {
        return false;
    }
    if(width < glwidth)
    {
        LL_WARNS() << "texture size is smaller than it should be." << LL_ENDL ;
        LL_WARNS() << "width: " << width << " glwidth: " << glwidth << " mWidth: " << mWidth <<
            " mCurrentDiscardLevel: " << (S32)mCurrentDiscardLevel << " discard_level: " << (S32)discard_level << LL_ENDL ;
        return false ;
    }

    if (width <= 0 || width > 2048 || height <= 0 || height > 2048 || ncomponents < 1 || ncomponents > 4)
    {
        LL_ERRS() << llformat("LLImageGL::readBackRaw: bogus params: %d x %d x %d",width,height,ncomponents) << LL_ENDL;
    }

    LLGLint is_compressed = 0;
    if (compressed_ok)
    {
        glGetTexLevelParameteriv(mTarget, gl_discard, GL_TEXTURE_COMPRESSED, (GLint*)&is_compressed);
    }

    //-----------------------------------------------------------------------------------------------
    GLenum error ;
    while((error = glGetError()) != GL_NO_ERROR)
    {
        LL_WARNS() << "GL Error happens before reading back texture. Error code: " << error << LL_ENDL ;
    }
    //-----------------------------------------------------------------------------------------------

    LLImageDataLock lock(imageraw);

    if (is_compressed)
    {
        LLGLint glbytes = 0;
        glGetTexLevelParameteriv(mTarget, gl_discard, GL_TEXTURE_COMPRESSED_IMAGE_SIZE, (GLint*)&glbytes);
        if (glbytes <= 0 || !imageraw->allocateDataSize(width, height, ncomponents, glbytes))
        {
            constexpr S64 MAX_GL_BYTES = 2048 * 2048;
            if (glbytes > 0 && glbytes <= MAX_GL_BYTES)
            {
                LLError::LLUserWarningMsg::showOutOfMemory();
                LL_ERRS() << "Memory allocation failed for reading back texture. Data size: " << glbytes << LL_ENDL;
            }
            else
            {
                LL_WARNS() << "Memory allocation failed for reading back texture. Data size is: " << glbytes << LL_ENDL;
                LL_WARNS() << "width: " << width << "height: " << height << "components: " << ncomponents << LL_ENDL;
            }
            return false ;
        }

        glGetCompressedTexImage(mTarget, gl_discard, (GLvoid*)(imageraw->getData()));
    }
    else
    {
        if(!imageraw->allocateDataSize(width, height, ncomponents))
        {
            constexpr F32 MAX_IMAGE_SIZE = 2048 * 2048;
            F32 size = (F32)width * (F32)height * (F32)ncomponents;
            if (size > 0 && size <= MAX_IMAGE_SIZE)
            {
                LLError::LLUserWarningMsg::showOutOfMemory();
                LL_ERRS() << "Memory allocation failed for reading back texture. Data size: " << size << LL_ENDL;
            }
            else
            {
                LL_WARNS() << "Memory allocation failed for reading back texture." << LL_ENDL;
                LL_WARNS() << "width: " << width << "height: " << height << "components: " << ncomponents << LL_ENDL;
            }
            return false ;
        }

        const LLGLenum read_format = resolveCoreProfilePixelFormat(mFormatPrimary);
        glGetTexImage(mTarget, gl_discard, read_format, mFormatType, (GLvoid*)(imageraw->getData()));
    }

    //-----------------------------------------------------------------------------------------------
    if((error = glGetError()) != GL_NO_ERROR)
    {
        LL_WARNS() << "GL Error happens after reading back texture. Error code: " << error << LL_ENDL ;
        imageraw->deleteData() ;

        while((error = glGetError()) != GL_NO_ERROR)
        {
            LL_WARNS() << "GL Error happens after reading back texture. Error code: " << error << LL_ENDL ;
        }

        return false ;
    }
    //-----------------------------------------------------------------------------------------------

    return true ;
}

void LLImageGL::destroyGLTexture()
{
    checkActiveThread();

    if (mTexName != 0)
    {
        if (mTextureMemory != S64Bytes(0))
        {
            mTextureMemory = (S64Bytes)0;
        }

        releaseBindlessAndDeleteOldTex(0, false, false);
        mCurrentDiscardLevel = -1; //invalidate mCurrentDiscardLevel.
        mGLTextureCreated = false;
    }

    // Invalidate pending jobs
    ++mAlphaAnalysisSerial;
}

//force to invalidate the gl texture, most likely a sculpty texture
void LLImageGL::forceToInvalidateGLTexture()
{
    checkActiveThread();
    if (mTexName != 0)
    {
        destroyGLTexture();
    }
    else
    {
        mCurrentDiscardLevel = -1 ; //invalidate mCurrentDiscardLevel.
    }
}

//----------------------------------------------------------------------------

void LLImageGL::setAddressMode(LLTexUnit::eTextureAddressMode mode)
{
    if (mBindlessHandle != 0 && mBindlessTexName == mTexName)
    {
        mAddressMode = mode;
        return;
    }

    if (mAddressMode != mode)
    {
        mTexOptionsDirty = true;
        mAddressMode = mode;
        sTextureMutateGen.fetch_add(1, std::memory_order_relaxed);
    }

    if (gGL.getTexUnit(gGL.getCurrentTexUnitIndex())->getCurrTexture() == mTexName)
    {
        gGL.getTexUnit(gGL.getCurrentTexUnitIndex())->setTextureAddressMode(mode);
        mTexOptionsDirty = false;
    }
}

void LLImageGL::setFilteringOption(LLTexUnit::eTextureFilterOptions option)
{
    if (mBindlessHandle != 0 && mBindlessTexName == mTexName)
    {
        mFilterOption = option;
        return;
    }

    if (mFilterOption != option)
    {
        mTexOptionsDirty = true;
        mFilterOption = option;
        sTextureMutateGen.fetch_add(1, std::memory_order_relaxed);
    }

    if (mTexName != 0 && gGL.getTexUnit(gGL.getCurrentTexUnitIndex())->getCurrTexture() == mTexName)
    {
        gGL.getTexUnit(gGL.getCurrentTexUnitIndex())->setTextureFilteringOption(option);
        mTexOptionsDirty = false;
        stop_glerror();
    }
}

bool LLImageGL::getIsResident(bool test_now)
{
    if (test_now)
    {
        if (mTexName != 0)
        {
            mIsResident = true;
        }
        else
        {
            mIsResident = false;
        }
    }

    return mIsResident;
}

S32 LLImageGL::getHeight(S32 discard_level) const
{
    if (discard_level < 0)
    {
        discard_level = llmax(mCurrentDiscardLevel, 0);
    }
    S32 height = mHeight >> discard_level;
    if (height < 1) height = 1;
    return height;
}

S32 LLImageGL::getWidth(S32 discard_level) const
{
    if (discard_level < 0)
    {
        discard_level = llmax(mCurrentDiscardLevel, 0);
    }
    S32 width = mWidth >> discard_level;
    if (width < 1) width = 1;
    return width;
}

S64 LLImageGL::getBytes(S32 discard_level) const
{
    if (discard_level < 0)
    {
        discard_level = llmax(mCurrentDiscardLevel, 0);
    }
    S32 w = mWidth>>discard_level;
    S32 h = mHeight>>discard_level;
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    return dataFormatBytes(mFormatPrimary, w, h);
}

S64 LLImageGL::getMipBytes(S32 discard_level) const
{
    if (discard_level < 0)
    {
        discard_level = llmax(mCurrentDiscardLevel, 0);
    }
    S32 w = mWidth>>discard_level;
    S32 h = mHeight>>discard_level;
    S64 res = dataFormatBytes(mFormatPrimary, w, h);
    if (mUseMipMaps)
    {
        while (w > 1 && h > 1)
        {
            w >>= 1; if (w == 0) w = 1;
            h >>= 1; if (h == 0) h = 1;
            res += dataFormatBytes(mFormatPrimary, w, h);
        }
    }
    return res;
}

bool LLImageGL::isJustBound() const
{
    return sLastFrameTime - mLastBindTime < 0.5f;
}

bool LLImageGL::getBoundRecently() const
{
    return (bool)(sLastFrameTime - mLastBindTime < MIN_TEXTURE_LIFETIME);
}

bool LLImageGL::getIsAlphaMask() const
{
    llassert_always(!sSkipAnalyzeAlpha);
    return mIsMask;
}

void LLImageGL::setTarget(const LLGLenum target, const LLTexUnit::eTextureType bind_target)
{
    mTarget = target;
    mBindTarget = bind_target;
}

const S8 INVALID_OFFSET = -99 ;
void LLImageGL::setNeedsAlphaAndPickMask(bool need_mask)
{
    if(mNeedsAlphaAndPickMask != need_mask)
    {
        mNeedsAlphaAndPickMask = need_mask;

        if(mNeedsAlphaAndPickMask)
        {
            mAlphaOffset = 0 ;
        }
        else //do not need alpha mask
        {
            mAlphaOffset = INVALID_OFFSET ;
            mIsMask = false;

            // Invalidate pending jobs
            ++mAlphaAnalysisSerial;
        }
    }
}

void LLImageGL::calcAlphaChannelOffsetAndStride()
{
    if(mAlphaOffset == INVALID_OFFSET)//do not need alpha mask
    {
        return ;
    }

    mAlphaStride = -1 ;
    switch (mFormatPrimary)
    {
    case GL_LUMINANCE:
    case GL_ALPHA:
        mAlphaStride = 1;
        break;
    case GL_LUMINANCE_ALPHA:
        mAlphaStride = 2;
        break;
    case GL_RED:
    case GL_RGB:
    case GL_SRGB:
        mNeedsAlphaAndPickMask = false;
        mIsMask = false;
        return; //no alpha channel.
    case GL_RGBA:
    case GL_SRGB_ALPHA:
        mAlphaStride = 4;
        break;
    case GL_BGRA:
        mAlphaStride = 4;
        break;
    default:
        break;
    }

    mAlphaOffset = -1 ;
    if (mFormatType == GL_UNSIGNED_BYTE)
    {
        mAlphaOffset = mAlphaStride - 1 ;
    }
    else if constexpr (std::endian::native == std::endian::little)
    {
        if (mFormatType == GL_UNSIGNED_INT_8_8_8_8)
        {
            mAlphaOffset = 0 ;
        }
        else if (mFormatType == GL_UNSIGNED_INT_8_8_8_8_REV)
        {
            mAlphaOffset = 3 ;
        }
    }
    else //big endian
    {
        if (mFormatType == GL_UNSIGNED_INT_8_8_8_8)
        {
            mAlphaOffset = 3 ;
        }
        else if (mFormatType == GL_UNSIGNED_INT_8_8_8_8_REV)
        {
            mAlphaOffset = 0 ;
        }
    }

    if( mAlphaStride < 1 || //unsupported format
        mAlphaOffset < 0 || //unsupported type
        (mFormatPrimary == GL_BGRA && mFormatType != GL_UNSIGNED_BYTE)) //unknown situation
    {
        LL_WARNS() << "Cannot analyze alpha for image with format type " << std::hex << mFormatType << std::dec << LL_ENDL;

        mNeedsAlphaAndPickMask = false ;
        mIsMask = false;
    }
}

bool LLImageGL::analyzeAlphaData(
    const void* data_in,
    U32 w,
    U32 h,
    S8 alpha_offset,
    S8 alpha_stride)
{
    if (!data_in)
    {
        return false;
    }

    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;

    U32 length = w * h;
    U32 alphatotal = 0;

    U32 sample[16];
    memset(sample, 0, sizeof(U32) * 16);

    // generate histogram of quantized alpha.
    // also add-in the histogram of a 2x2 box-sampled version.  The idea is
    // this will mid-skew the data (and thus increase the chances of not
    // being used as a mask) from high-frequency alpha maps which
    // suffer the worst from aliasing when used as alpha masks.
    if (w >= 2 && h >= 2)
    {
        llassert(w % 2 == 0);
        llassert(h % 2 == 0);
        // Full 2x2 coverage matching stock Firestorm so thin-strand hair textures classify identically for auto-masking.
        constexpr U32 step = 2u;
        const U32 row_bytes = w * alpha_stride;
        const U32 x_step_bytes = step * alpha_stride;
        U32 sampled_pixels = 0;
        const GLubyte* rowstart = ((const GLubyte*)data_in) + alpha_offset;
        for (U32 y = 0; y < h; y += step)
        {
            const unsigned char* current = rowstart;
            for (U32 x = 0; x < w; x += step)
            {
                const U32 s1 = current[0];
                const U32 s2 = current[row_bytes];
                const U32 s3 = current[alpha_stride];
                const U32 s4 = current[row_bytes + alpha_stride];
                current += x_step_bytes;

                const U32 asum = (s1 + s2 + s3 + s4);
                alphatotal += asum * 2u;

                ++sample[s1 >> 4];
                ++sample[s2 >> 4];
                ++sample[s3 >> 4];
                ++sample[s4 >> 4];
                sample[asum >> 6] += 4;
                sampled_pixels += 8u;
            }

            rowstart += static_cast<size_t>(step) * row_bytes;
        }
        length = sampled_pixels;
    }
    else
    {
        const unsigned char* current = ((const unsigned char*)data_in) + alpha_offset;
        for (U32 i = 0; i < length; i++)
        {
            const U32 s1 = *current;
            alphatotal += s1;
            ++sample[s1 / 16];
            current += alpha_stride;
        }
    }

    // if more than 1/16th of alpha samples are mid-range, this
    // shouldn't be treated as a 1-bit mask

    // also, if all of the alpha samples are clumped on one half
    // of the range (but not at an absolute extreme), then consider
    // this to be an intentional effect and don't treat as a mask.

    U32 midrangetotal = 0;
    for (U32 i = 2; i < 13; i++)
    {
        midrangetotal += sample[i];
    }
    U32 lowerhalftotal = 0;
    for (U32 i = 0; i < 8; i++)
    {
        lowerhalftotal += sample[i];
    }
    U32 upperhalftotal = 0;
    for (U32 i = 8; i < 16; i++)
    {
        upperhalftotal += sample[i];
    }

    if (midrangetotal > length / 48 ||
        (lowerhalftotal == length && alphatotal != 0) ||
        (upperhalftotal == length && alphatotal != 255 * length))
    {
        return false; // not suitable for masking
    }
    else
    {
        return true; // is a mask
    }
}

void LLImageGL::analyzeAlpha(const void* data_in, U32 w, U32 h)
{
    // if mNeedsAlphaAndPickMask is true, then offset and stride are supposed to be valid.
    if (!data_in || sSkipAnalyzeAlpha || !mNeedsAlphaAndPickMask)
        return;

    // Run fast strided alpha analysis inline (zero 4MB heap alloc + memcpy stall on main thread)
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    ++mAlphaAnalysisSerial;
    mIsMask = analyzeAlphaData(data_in, w, h, mAlphaOffset, mAlphaStride);
}

//----------------------------------------------------------------------------
U32 LLImageGL::createPickMask(S32 pWidth, S32 pHeight)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    freePickMask();
    U32 pick_width = pWidth/2 + 1;
    U32 pick_height = pHeight/2 + 1;

    U32 size = pick_width * pick_height;
    size = (size + 7) / 8; // pixelcount-to-bits
    mPickMask = new U8[size];
    mPickMaskWidth = pick_width - 1;
    mPickMaskHeight = pick_height - 1;

    memset(mPickMask, 0, sizeof(U8) * size);

    return size;
}

//----------------------------------------------------------------------------
void LLImageGL::freePickMask()
{
    if (mPickMask != nullptr)
    {
        delete [] mPickMask;
    }
    mPickMask = nullptr;
    mPickMaskWidth = mPickMaskHeight = 0;
}

bool LLImageGL::isCompressed()
{
    llassert(mFormatPrimary != 0);
    // *NOTE: Not all compressed formats are included here.
    bool is_compressed = false;
    switch (mFormatPrimary)
    {
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
    case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT:
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
    case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT:
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
    case GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT:
        is_compressed = true;
        break;
    default:
        break;
    }
    return is_compressed;
}

//----------------------------------------------------------------------------
void LLImageGL::updatePickMask(S32 width, S32 height, const U8* data_in)
{
    if(!mNeedsAlphaAndPickMask)
    {
        return ;
    }

    if (mFormatType != GL_UNSIGNED_BYTE ||
        ((mFormatPrimary != GL_RGBA)
      && (mFormatPrimary != GL_SRGB_ALPHA)))
    {
        //cannot generate a pick mask for this texture
        freePickMask();
        return;
    }


#ifdef SHOW_ASSERT
    const U32 pickSize = createPickMask(width, height);
#else // SHOW_ASSERT
    createPickMask(width, height);
#endif // SHOW_ASSERT

    U32 pick_bit = 0;

    if ((width & 15) == 0)
    {
        // Fast branchless path: 16 horizontal RGBA pixels -> 8 sampled pixels (step 2) -> 1 output byte
        U8* dst = mPickMask;
        const S32 row_stride = width * 4;
        for (S32 y = 0; y < height; y += 2)
        {
            const U8* row = data_in + static_cast<size_t>(y) * row_stride + 3;
            for (S32 x = 0; x < width; x += 16)
            {
                U8 mask = static_cast<U8>(
                      ((row[0]  > 32) << 0)
                    | ((row[8]  > 32) << 1)
                    | ((row[16] > 32) << 2)
                    | ((row[24] > 32) << 3)
                    | ((row[32] > 32) << 4)
                    | ((row[40] > 32) << 5)
                    | ((row[48] > 32) << 6)
                    | ((row[56] > 32) << 7));
                *dst++ = mask;
                row += 64;
            }
        }
    }
    else
    {
        for (S32 y = 0; y < height; y += 2)
        {
            const U8* row = data_in + static_cast<size_t>(y) * width * 4 + 3;
            for (S32 x = 0; x < width; x += 2)
            {
                if (*row > 32)
                {
                    U32 pick_idx = pick_bit >> 3;
                    U32 pick_offset = pick_bit & 7;
                    llassert(pick_idx < pickSize);
                    mPickMask[pick_idx] |= static_cast<U8>(1u << pick_offset);
                }
                row += 8;
                ++pick_bit;
            }
        }
    }
}

// [RLVa:KB] - Checked: RLVa-2.2 (@setoverlay)
bool LLImageGL::getMask(const LLVector2 &tc) const
// [/RLVa:KB]
{
    bool res = true;

    if (mPickMask)
    {
        F32 u,v;
        if (LL_LIKELY(tc.isFinite()))
        {
            u = tc.mV[0] - floorf(tc.mV[0]);
            v = tc.mV[1] - floorf(tc.mV[1]);
        }
        else
        {
            LL_WARNS_ONCE("render") << "Ugh, non-finite u/v in mask pick" << LL_ENDL;
            u = v = 0.f;
        }

        if (LL_UNLIKELY(u < 0.f || u > 1.f ||
                v < 0.f || v > 1.f))
        {
            LL_WARNS_ONCE("render") << "Ugh, u/v out of range in image mask pick" << LL_ENDL;
            u = v = 0.f;
        }

        S32 x = llfloor(u * mPickMaskWidth);
        S32 y = llfloor(v * mPickMaskHeight);

        if (LL_UNLIKELY(x > mPickMaskWidth))
        {
            LL_WARNS_ONCE("render") << "Ooh, width overrun on pick mask read, that coulda been bad." << LL_ENDL;
            x = llmax((U16)0, mPickMaskWidth);
        }
        if (LL_UNLIKELY(y > mPickMaskHeight))
        {
            LL_WARNS_ONCE("render") << "Ooh, height overrun on pick mask read, that woulda been bad." << LL_ENDL;
            y = llmax((U16)0, mPickMaskHeight);
        }

        S32 idx = y*mPickMaskWidth+x;
        S32 offset = idx%8;

        res = (mPickMask[idx/8] & (1 << offset)) != 0;
    }

    return res;
}

void LLImageGL::setCurTexSizebar(S32 index, bool /*set_pick_size*/)
{
    sCurTexSizeBar = index;
}

bool LLImageGL::scaleDownCompressed(S32 desired_discard, S32 mip, S32 desired_width, S32 desired_height)
{
    if (mip <= 0 || mip >= mMipLevels || desired_width < 4 || desired_height < 4)
    {
        return false;
    }
    LLGLuint new_tex = 0;
    LLImageGL::generateTextures(1, &new_tex);
    if (!new_tex)
    {
        return false;
    }
    S32 dst_mips = 1;
    const LLGLuint old_tex = mTexName;
    const LLGLenum comp_fmt = static_cast<LLGLenum>(mFormatInternal);
    if (LLBC7Compressor::downscaleBC7(old_tex, new_tex, mMipLevels, mip, desired_width, desired_height, mHasMipMaps, dst_mips, comp_fmt))
    {
        releaseBindlessAndDeleteOldTex(new_tex, true, true);
        mMipLevels = dst_mips;
        gGL.getTexUnit(0)->bind(this, false, true);
        alloc_tex_image(desired_width, desired_height, comp_fmt, 1);
        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        mCurrentDiscardLevel = desired_discard;
        return true;
    }
    LLImageGL::deleteTextures(1, &new_tex);
    return false;
}

bool LLImageGL::scaleDownViaFBO(S32 desired_width, S32 desired_height)
{
    glViewport(0, 0, desired_width, desired_height);

    // draw a full screen triangle
    if (!gGL.getTexUnit(0)->bind(this, true, true))
    {
        LL_WARNS_ONCE("LLImageGL") << "Failed to bind texture for downscaling." << LL_ENDL;
        return false;
    }
    TexUnitUnbindGuard unbind_guard(LLTexUnit::TT_TEXTURE);

    glDrawArrays(GL_TRIANGLES, 0, 3);

#if LL_DARWIN
    // On mac OS, flush before freeing, otherwise the texture may be
    // freed before Metal's 'lazy' evaluation/restoration behavior triggers.
    glFlush();
#endif

    const bool swapped_bindless = (mBindlessHandle != 0);
    if (swapped_bindless)
    {
        if (!swapBindlessTexNameForMutation(true))
        {
            return false;
        }
    }
    else
    {
        free_tex_image(mTexName);
    }

    U32 pix_fmt = mFormatPrimary;
    S32 int_fmt = mFormatInternal;
    resolveScaleDownFormats(mTarget, swapped_bindless, pix_fmt, int_fmt);

    glTexImage2D(mTarget, 0, int_fmt, desired_width, desired_height, 0, pix_fmt, mFormatType, nullptr);
    glCopyTexSubImage2D(mTarget, 0, 0, 0, 0, 0, desired_width, desired_height);
    alloc_tex_image(desired_width, desired_height, int_fmt, 1);

    mTexOptionsDirty = true;

    if (mHasMipMaps)
    { // generate mipmaps if needed
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("scaleDown - glGenerateMipmap");
        gGL.getTexUnit(0)->bind(this);
        glGenerateMipmap(mTarget);
        mMipLevels = calcMipLevelCount(desired_width, desired_height);
    }
    else
    {
        mMipLevels = 1;
    }

    return true;
}

bool LLImageGL::scaleDownViaPBO(S32 desired_discard, S32 mip, S32 desired_width, S32 desired_height)
{
    if (!mHasMipMaps || mip <= 0 || (mMipLevels > 0 && mip >= mMipLevels))
    {
        return false;
    }

    const U64 size = getBytes(desired_discard);
    llassert(size <= 2048 * 2048 * 4); // we shouldn't be using this method to downscale huge textures, but it'll work
    gGL.getTexUnit(0)->bind(this, false, true);
    TexUnitUnbindGuard unbind_guard(LLTexUnit::TT_TEXTURE);

    if (sScratchPBO == 0)
    {
        glGenBuffers(1, &sScratchPBO);
        sScratchPBOSize = 0;
    }

    glBindBuffer(GL_PIXEL_PACK_BUFFER, sScratchPBO);

    if (size > sScratchPBOSize)
    {
        glBufferData(GL_PIXEL_PACK_BUFFER, size, nullptr, GL_STREAM_COPY);
        sScratchPBOSize = static_cast<U32>(size);
    }

    const LLGLenum read_format = resolveCoreProfilePixelFormat(mFormatPrimary);
    glGetTexImage(mTarget, mip, read_format, mFormatType, nullptr);

    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    const bool swapped_bindless = (mBindlessHandle != 0);
    if (swapped_bindless)
    {
        if (!swapBindlessTexNameForMutation(true))
        {
            return false;
        }
    }
    else
    {
        free_tex_image(mTexName);
    }

    U32 pix_fmt = mFormatPrimary;
    S32 int_fmt = mFormatInternal;
    resolveScaleDownFormats(mTarget, swapped_bindless, pix_fmt, int_fmt);

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, sScratchPBO);
    glTexImage2D(mTarget, 0, int_fmt, desired_width, desired_height, 0, pix_fmt, mFormatType, nullptr);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

    alloc_tex_image(desired_width, desired_height, int_fmt, 1);

    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_TEXTURE("scaleDown - glGenerateMipmap");
        glGenerateMipmap(mTarget);
        mMipLevels = calcMipLevelCount(desired_width, desired_height);
    }

    return true;
}

bool LLImageGL::scaleDown(S32 desired_discard)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;

    if (mTarget != GL_TEXTURE_2D
        || mFormatInternal == -1) // not initialized
    {
        return false;
    }

    desired_discard = llmin(desired_discard, mMaxDiscardLevel);

    if (desired_discard <= mCurrentDiscardLevel)
    {
        return false;
    }

    const S32 mip = desired_discard - mCurrentDiscardLevel;
    const S32 desired_width = getWidth(desired_discard);
    const S32 desired_height = getHeight(desired_discard);

    if (mFormatInternal == GL_COMPRESSED_RGBA_BPTC_UNORM || mFormatInternal == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT)
    {
        return scaleDownCompressed(desired_discard, mip, desired_width, desired_height);
    }

    const bool scaled = (gGLManager.mDownScaleMethod == 0)
        ? scaleDownViaFBO(desired_width, desired_height)
        : scaleDownViaPBO(desired_discard, mip, desired_width, desired_height);
    if (!scaled)
    {
        return false;
    }

    mCurrentDiscardLevel = desired_discard;
    return true;
}


//----------------------------------------------------------------------------
#if LL_IMAGEGL_THREAD_CHECK
void LLImageGL::checkActiveThread()
{
    llassert(mActiveThread == LLThread::currentID());
}
#endif

//----------------------------------------------------------------------------

LLImageGLThread::LLImageGLThread(LLWindow* window)
    // We want exactly one thread.
    : LL::ThreadPool("LLImageGL", 1)
    , mWindow(window)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    mFinished = false;

    mContext = mWindow->createSharedContext();

    // <FS:ND> If context creating is not supported (SDL1), mark texture thread disabled and exit
    if( !mContext )
    {
        sEnabledTextures = false;
        mFinished = true;
        return;
    }
    // </FS:ND>

    LL::ThreadPool::start();
}

void LLImageGLThread::run()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_TEXTURE;
    // We must perform setup on this thread before actually servicing our
    // WorkQueue, likewise cleanup afterwards.
    mWindow->makeContextCurrent(mContext);
    gGL.init(false);
    LL_PROFILER_GPU_CONTEXT_NS("LLImageGL Context", 17);
    LL::ThreadPool::run();
    gGL.shutdown();
    mWindow->destroySharedContext(mContext);
}

