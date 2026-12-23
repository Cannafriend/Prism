/**
 * @file llglslshader.cpp
 * @brief GLSL helper functions and state.
 *
 * $LicenseInfo:firstyear=2005&license=viewerlgpl$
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

#include "linden_common.h"

#include "llglslshader.h"

#include "llshadermgr.h"
#include "llfile.h"
#include "llrender.h"
#include "llvertexbuffer.h"
#include "llrendertarget.h"

#include "hbxxh.h"
#include "llsdserialize.h"

#include <algorithm>
#include <cstring>

#if LL_DARWIN
#include "OpenGL/OpenGL.h"
#endif

GLuint LLGLSLShader::sCurBoundShader = 0;
LLGLSLShader* LLGLSLShader::sCurBoundShaderPtr = nullptr;
S32 LLGLSLShader::sIndexedTextureChannels = 0;
U32 LLGLSLShader::sMaxGLTFMaterials = 0;
U32 LLGLSLShader::sMaxGLTFNodes = 0;
bool LLGLSLShader::sProfileEnabled = false;
bool LLGLSLShader::sCanProfile = true;
std::set<LLGLSLShader*> LLGLSLShader::sInstances;
LLGLSLShader::defines_map_t LLGLSLShader::sGlobalDefines;
U64 LLGLSLShader::sTotalTimeElapsed = 0;
U32 LLGLSLShader::sTotalTrianglesDrawn = 0;
U64 LLGLSLShader::sTotalSamplesDrawn = 0;
U32 LLGLSLShader::sTotalBinds = 0;
boost::json::value LLGLSLShader::sDefaultStats;

//UI shader -- declared here so llui_libtest will link properly
LLGLSLShader    gUIProgram;
LLGLSLShader    gSolidColorProgram;

// NOTE: Keep gShaderConsts* and LLGLSLShader::ShaderConsts_e in sync!
const std::string gShaderConstsKey[LLGLSLShader::NUM_SHADER_CONSTS] =
{
      "LL_SHADER_CONST_CLOUD_MOON_DEPTH"
    , "LL_SHADER_CONST_STAR_DEPTH"
};

// NOTE: Keep gShaderConsts* and LLGLSLShader::ShaderConsts_e in sync!
const std::string gShaderConstsVal[LLGLSLShader::NUM_SHADER_CONSTS] =
{
      "0.99998" // SHADER_CONST_CLOUD_MOON_DEPTH // SL-14113
    , "0.99999" // SHADER_CONST_STAR_DEPTH       // SL-14113
};


namespace
{
enum class ShaderAttemptResult
{
    Success,
    RetryableFailure,
    FatalFailure
};

void deleteQueryIfValid(U32& query)
{
    if (query)
    {
        glDeleteQueries(1, &query);
        query = 0;
    }
}

void resetShaderHashes(LLGLSLShader& shader)
{
    for (U32 i = 0; i < LLRender::NUM_MATRIX_MODES; ++i)
    {
        shader.mMatHash[i] = 0xFFFFFFFF;
    }
    shader.mLightHash = 0xFFFFFFFF;
}

bool compileAndAttachSources(LLGLSLShader& shader)
{
    shader.mUsingBinaryProgram = LLShaderMgr::instance()->loadCachedProgramBinary(&shader);
    if (shader.mUsingBinaryProgram)
    {
        return true;
    }

    bool success = true;
    for (const auto& file_entry : shader.mShaderFiles)
    {
        GLuint shader_handle = LLShaderMgr::instance()->loadShaderFile(
            file_entry.first,
            shader.mShaderLevel,
            file_entry.second,
            &shader.mDefines,
            shader.mFeatures.mIndexedTextureChannels);
        LL_DEBUGS("ShaderLoading") << "SHADER FILE: " << file_entry.first
                                   << " mShaderLevel=" << shader.mShaderLevel << LL_ENDL;
        if (shader_handle)
        {
            shader.attachObject(shader_handle);
        }
        else
        {
            success = false;
        }
    }

    return success;
}

void configureIndexedTextureChannels(LLGLSLShader& shader)
{
    llassert(shader.mFeatures.mIndexedTextureChannels == LLGLSLShader::sIndexedTextureChannels); // these numbers must always match
    shader.bind();
    const S32 channel_count = shader.mFeatures.mIndexedTextureChannels;

    for (S32 i = 0; i < channel_count; ++i)
    {
        LLStaticHashedString uni_name(llformat("tex%d", i));
        shader.uniform1i(uni_name, i);
    }

    // Adjust any texture channels that might have been overwritten
    for (U32 i = 0; i < shader.mTexture.size(); ++i)
    {
        if (shader.mTexture[i] > -1)
        {
            const S32 new_tex = shader.mTexture[i] + channel_count;
            shader.uniform1i(i, new_tex);
            shader.mTexture[i] = new_tex;
        }
    }

    // Get the true number of active texture channels
    shader.mActiveTextureChannels = channel_count;
    for (const auto& tex : shader.mTexture)
    {
        shader.mActiveTextureChannels = llmax(shader.mActiveTextureChannels, tex + 1);
    }

    // When indexed texture channels are used, enforce an upper limit of 16
    // to catch regressions on hardware limited to 16 texture channels.
    llassert(shader.mActiveTextureChannels <= 16);
    shader.unbind();
}

void logActiveTextureChannels(const LLGLSLShader& shader)
{
    LL_DEBUGS("GLSLTextureChannels") << shader.mName << " has " << shader.mActiveTextureChannels
                                     << " active texture channels" << LL_ENDL;

    for (U32 i = 0; i < shader.mTexture.size(); ++i)
    {
        if (shader.mTexture[i] > -1)
        {
            LL_DEBUGS("GLSLTextureChannels") << "Texture " << LLShaderMgr::instance()->mReservedUniforms[i]
                                             << " assigned to channel " << shader.mTexture[i] << LL_ENDL;
        }
    }
}

ShaderAttemptResult createShaderAttempt(LLGLSLShader& shader)
{
    resetShaderHashes(shader);

    llassert_always(!shader.mShaderFiles.empty());

#if LL_DARWIN
    if (!gGLManager.mIsApple)
    {
        // work-around missing mix(vec3,vec3,bvec3)
        shader.mDefines["OLD_SELECT"] = "1";
    }
#endif

    shader.mShaderHash = shader.hash();

    shader.mProgramObject = glCreateProgram();
    if (shader.mProgramObject == 0)
    {
        LL_SHADER_LOADING_WARNS() << "Failed to create handle for shader: " << shader.mName << LL_ENDL;
        return ShaderAttemptResult::FatalFailure;
    }

    bool success = compileAndAttachSources(shader);

    // Attach existing feature shader objects
    if (!LLShaderMgr::instance()->attachShaderFeatures(&shader))
    {
        return ShaderAttemptResult::FatalFailure;
    }

    // Map attributes and uniforms
    if (success)
    {
        success = shader.mapAttributes();
    }
    if (success)
    {
        success = shader.mapUniforms();
    }

    return success ? ShaderAttemptResult::Success : ShaderAttemptResult::RetryableFailure;
}

S32 uniformComponentCount(GLenum type)
{
    struct TypeComponents
    {
        GLenum type;
        S32 components;
    };

    static constexpr TypeComponents kTypeComponents[] = {
        { GL_FLOAT_VEC2, 2 },
        { GL_FLOAT_VEC3, 3 },
        { GL_FLOAT_VEC4, 4 },
        { GL_DOUBLE, 2 },
        { GL_DOUBLE_VEC2, 4 },
        { GL_DOUBLE_VEC3, 6 },
        { GL_DOUBLE_VEC4, 8 },
        { GL_INT_VEC2, 2 },
        { GL_INT_VEC3, 3 },
        { GL_INT_VEC4, 4 },
        { GL_UNSIGNED_INT_VEC2, 2 },
        { GL_UNSIGNED_INT_VEC3, 3 },
        { GL_UNSIGNED_INT_VEC4, 4 },
        { GL_BOOL_VEC2, 2 },
        { GL_BOOL_VEC3, 3 },
        { GL_BOOL_VEC4, 4 },
        { GL_FLOAT_MAT2, 4 },
        { GL_FLOAT_MAT3, 9 },
        { GL_FLOAT_MAT4, 16 },
        { GL_FLOAT_MAT2x3, 6 },
        { GL_FLOAT_MAT2x4, 8 },
        { GL_FLOAT_MAT3x2, 6 },
        { GL_FLOAT_MAT3x4, 12 },
        { GL_FLOAT_MAT4x2, 8 },
        { GL_FLOAT_MAT4x3, 12 },
        { GL_DOUBLE_MAT2, 8 },
        { GL_DOUBLE_MAT3, 18 },
        { GL_DOUBLE_MAT4, 32 },
        { GL_DOUBLE_MAT2x3, 12 },
        { GL_DOUBLE_MAT2x4, 16 },
        { GL_DOUBLE_MAT3x2, 12 },
        { GL_DOUBLE_MAT3x4, 24 },
        { GL_DOUBLE_MAT4x2, 16 },
        { GL_DOUBLE_MAT4x3, 24 },
    };

    for (const auto& entry : kTypeComponents)
    {
        if (entry.type == type)
        {
            return entry.components;
        }
    }

    return 1;
}

void registerReservedUniform(LLGLSLShader& shader, const char* name, GLint location, GLenum type, GLint array_size)
{
    const auto& reserved = LLShaderMgr::instance()->mReservedUniforms;
    for (size_t i = 0; i < reserved.size(); ++i)
    {
        if (shader.mUniform[i] == -1 && reserved[i] == name)
        {
            shader.mUniform[i] = location;
            shader.mTexture[i] = shader.mapUniformTextureChannel(location, type, array_size);
            if (shader.mTexture[i] != -1)
            {
                LL_DEBUGS("GLSLTextureChannels") << name << " assigned to texture channel "
                                                 << shader.mTexture[i] << LL_ENDL;
            }
            return;
        }
    }
}

bool hasAnySecondaryMaterialUniform(GLuint program, const char* const* names, size_t count)
{
    for (size_t k = 1; k < count; ++k)
    {
        if (glGetUniformLocation(program, names[k]) != -1)
        {
            return true;
        }
    }
    return false;
}

void findActiveUniformIndices(GLuint program, GLint active_count, const char* const* names, S32* out_indices, size_t count)
{
    for (S32 i = 0; i < active_count; ++i)
    {
        GLenum type = GL_NONE;
        GLsizei length = 0;
        GLint size = -1;
        char name[1024]; /* Flawfinder: ignore */
        name[0] = '\0';
        glGetActiveUniform(program, i, 1024, &length, &size, &type, (GLchar*)name);

        for (size_t k = 0; k < count; ++k)
        {
            if (out_indices[k] == -1 && std::strcmp(name, names[k]) == 0)
            {
                out_indices[k] = i;
                break;
            }
        }
    }
}

bool hasUniformBefore(const S32* indices, size_t count, S32 target)
{
    for (size_t k = 1; k < count; ++k)
    {
        if (indices[k] != -1 && indices[k] < target)
        {
            return true;
        }
    }
    return false;
}

void prioritizeDiffuseMapUniforms(LLGLSLShader& shader, GLint active_count, std::vector<U8>& mapped)
{
    // Legacy render paths (e.g. LLRenderPass::pushBatch, LLDrawPoolAlpha) hardcode texture
    // unit 0 for diffuse textures and texture_matrix0. Because glGetActiveUniform order is
    // driver-defined, ensure diffuseMap is mapped before other material samplers so it
    // consistently claims texture channel 0.
    static constexpr const char* kPriorityNames[] = {
        "diffuseMap",
        "specularMap",
        "bumpMap",
        "environmentMap",
        "reflectionMap",
        "altDiffuseMap",
    };
    static constexpr size_t kPriorityCount = LL_ARRAY_SIZE(kPriorityNames);

    if (glGetUniformLocation(shader.mProgramObject, kPriorityNames[0]) == -1
        || !hasAnySecondaryMaterialUniform(shader.mProgramObject, kPriorityNames, kPriorityCount))
    {
        return;
    }

    S32 active_indices[kPriorityCount];
    for (size_t k = 0; k < kPriorityCount; ++k)
    {
        active_indices[k] = -1;
    }

    findActiveUniformIndices(shader.mProgramObject, active_count, kPriorityNames, active_indices, kPriorityCount);

    const S32 diffuse_index = active_indices[0];
    if (diffuse_index == -1 || !hasUniformBefore(active_indices, kPriorityCount, diffuse_index))
    {
        return;
    }

    for (size_t k = 0; k < kPriorityCount; ++k)
    {
        const S32 idx = active_indices[k];
        if (idx >= 0 && idx < active_count)
        {
            shader.mapUniform(idx);
            mapped[static_cast<size_t>(idx)] = 1;
        }
    }
}

void bindUniformBlocks(LLGLSLShader& shader)
{
    // Set up block binding, in a way supported by Apple (rather than binding = 1 in .glsl).
    // See slide 35 and more of https://docs.huihoo.com/apple/wwdc/2011/session_420__advances_in_opengl_for_mac_os_x_lion.pdf
    static constexpr const char* kUboNames[] = {
        "ReflectionProbes",    // UB_REFLECTION_PROBES
        "GLTFJoints",          // UB_GLTF_JOINTS
        "GLTFNodes",           // UB_GLTF_NODES
        "GLTFMaterials",       // UB_GLTF_MATERIALS
        "AvatarMatrixPalette", // UB_AVATAR_MATRIX_PALETTE
    };

    static_assert(LL_ARRAY_SIZE(kUboNames) == LLGLSLShader::NUM_UNIFORM_BLOCKS,
                  "kUboNames must stay in sync with LLGLSLShader::UniformBlock");

    for (U32 i = 0; i < LLGLSLShader::NUM_UNIFORM_BLOCKS; ++i)
    {
        const GLuint ubo_block_index = glGetUniformBlockIndex(shader.mProgramObject, kUboNames[i]);
        if (ubo_block_index != GL_INVALID_INDEX)
        {
            glUniformBlockBinding(shader.mProgramObject, ubo_block_index, i);
        }
    }

    bool has_rigged_bindless = false;
    if (gGLManager.mHasRiggedSSBO && gGLManager.mHasBindlessTexture && glGetProgramResourceIndex != nullptr)
    {
        const GLuint ssbo_idx = glGetProgramResourceIndex(shader.mProgramObject, GL_SHADER_STORAGE_BLOCK, "RiggedDrawDataSSBO");
        if (ssbo_idx != GL_INVALID_INDEX)
        {
            if (glGetProgramResourceiv != nullptr)
            {
                const GLenum prop = GL_REFERENCED_BY_FRAGMENT_SHADER;
                GLint referenced = GL_FALSE;
                glGetProgramResourceiv(shader.mProgramObject, GL_SHADER_STORAGE_BLOCK, ssbo_idx, 1, &prop, 1, nullptr, &referenced);
                has_rigged_bindless = (referenced == GL_TRUE);
            }
            else
            {
                has_rigged_bindless = true;
            }
        }
    }
    shader.mHasRiggedBindless = has_rigged_bindless;
}

inline S32 resolveTextureChannel(const LLGLSLShader& shader, S32 uniform)
{
    if (uniform < 0 || uniform >= static_cast<S32>(shader.mTexture.size()))
    {
        LL_WARNS_ONCE("Shader") << "Uniform index out of bounds. Size: "
                                << static_cast<S32>(shader.mTexture.size()) << " index: " << uniform << LL_ENDL;
        llassert(false);
        return -1;
    }

    return shader.mTexture[uniform];
}

S32 findReservedUniformIndex(LLGLSLShader& shader, const std::string& uniform)
{
    const GLint location = shader.getUniformLocation(LLStaticHashedString(uniform));
    if (location < 0)
    {
        return -1;
    }

    for (size_t i = 0; i < shader.mUniform.size(); ++i)
    {
        if (shader.mUniform[i] == location)
        {
            return static_cast<S32>(i);
        }
    }

    return -1;
}

inline GLint resolveUniformLocation(const LLGLSLShader& shader, U32 index)
{
    if (!shader.mProgramObject)
    {
        return -1;
    }

    if (shader.mUniform.size() <= index)
    {
        LL_WARNS_ONCE("Shader") << "Uniform index out of bounds. Size: "
                                << static_cast<S32>(shader.mUniform.size()) << " index: " << index << LL_ENDL;
        llassert(false);
        return -1;
    }

    return shader.mUniform[index];
}

template <typename GlSetter>
inline void setCachedUniform(LLGLSLShader& shader, GLint location, const LLVector4& vec, bool force_update, GlSetter&& gl_call)
{
    if (location < 0)
    {
        return;
    }

    if (static_cast<U32>(location) < static_cast<U32>(LLGLSLShader::kMaxFlatUniformLocations))
    {
        const size_t idx = static_cast<size_t>(location);
        if (idx >= shader.mValueVec.size())
        {
            shader.mValueVec.resize(idx + 1);
            shader.mValueVecValid.resize(idx + 1, 0u);
        }
        if (!shader.mValueVecValid[idx])
        {
            gl_call();
            shader.mValueVec[idx] = vec;
            shader.mValueVecValid[idx] = 1u;
        }
        else if (force_update || shader.mValueVec[idx] != vec)
        {
            gl_call();
            shader.mValueVec[idx] = vec;
        }
        return;
    }

    auto iter = shader.mValue.find(location);
    if (iter == shader.mValue.end())
    {
        gl_call();
        shader.mValue.emplace(location, vec);
    }
    else if (force_update || iter->second != vec)
    {
        gl_call();
        iter->second = vec;
    }
}

template <typename GlSetter>
inline void setCachedIntUniform(LLGLSLShader& shader, GLint location, U32 x, U32 y, U32 z, U32 w, bool force_update, GlSetter&& gl_call)
{
    if (location < 0)
    {
        return;
    }

    const U32 words[4] = { x, y, z, w };
    static_assert(sizeof(LLVector4) == sizeof(words), "LLVector4 must hold 4x32-bit words");

    if (static_cast<U32>(location) < static_cast<U32>(LLGLSLShader::kMaxFlatUniformLocations))
    {
        const size_t idx = static_cast<size_t>(location);
        if (idx >= shader.mValueVec.size())
        {
            shader.mValueVec.resize(idx + 1);
            shader.mValueVecValid.resize(idx + 1, 0u);
        }
        if (!shader.mValueVecValid[idx])
        {
            gl_call();
            std::memcpy(&shader.mValueVec[idx], words, sizeof(words));
            shader.mValueVecValid[idx] = 1u;
        }
        else if (force_update || std::memcmp(&shader.mValueVec[idx], words, sizeof(words)) != 0)
        {
            gl_call();
            std::memcpy(&shader.mValueVec[idx], words, sizeof(words));
        }
        return;
    }

    auto iter = shader.mValue.find(location);
    if (iter == shader.mValue.end())
    {
        gl_call();
        LLVector4& dst = shader.mValue[location];
        std::memcpy(&dst, words, sizeof(words));
    }
    else if (force_update || std::memcmp(&iter->second, words, sizeof(words)) != 0)
    {
        gl_call();
        std::memcpy(&iter->second, words, sizeof(words));
    }
}

void hashShaderFeatures(HBXXH128& hash_obj, const LLShaderFeatures& features)
{
    hash_obj.update(&features.mIndexedTextureChannels, sizeof(features.mIndexedTextureChannels));
    const U8 flags[] = {
        static_cast<U8>(features.calculatesLighting),
        static_cast<U8>(features.calculatesAtmospherics),
        static_cast<U8>(features.hasLighting),
        static_cast<U8>(features.isAlphaLighting),
        static_cast<U8>(features.isSpecular),
        static_cast<U8>(features.hasTransport),
        static_cast<U8>(features.hasSkinning),
        static_cast<U8>(features.hasObjectSkinning),
        static_cast<U8>(features.mGLTF),
        static_cast<U8>(features.hasAtmospherics),
        static_cast<U8>(features.hasGamma),
        static_cast<U8>(features.hasShadows),
        static_cast<U8>(features.hasAmbientOcclusion),
        static_cast<U8>(features.hasSrgb),
        static_cast<U8>(features.isDeferred),
        static_cast<U8>(features.hasFullGBuffer),
        static_cast<U8>(features.hasScreenSpaceReflections),
        static_cast<U8>(features.hasAlphaMask),
        static_cast<U8>(features.hasReflectionProbes),
        static_cast<U8>(features.attachNothing),
        static_cast<U8>(features.hasHeroProbes),
        static_cast<U8>(features.isPBRTerrain),
        static_cast<U8>(features.hasTonemap),
    };
    hash_obj.update(flags, sizeof(flags));
}
} // namespace

//===============================
// LLGLSL Shader implementation
//===============================

//static
void LLGLSLShader::initProfile()
{
    sProfileEnabled = true;
    sTotalTimeElapsed = 0;
    sTotalTrianglesDrawn = 0;
    sTotalSamplesDrawn = 0;
    sTotalBinds = 0;

    for (auto ptr : sInstances)
    {
        ptr->clearStats();
    }
}


//static
void LLGLSLShader::finishProfile(boost::json::value& statsv)
{
    sProfileEnabled = false;

    if (! statsv.is_null())
    {
        std::vector<LLGLSLShader*> sorted(sInstances.begin(), sInstances.end());
        std::sort(sorted.begin(), sorted.end(), [](const LLGLSLShader* lhs, const LLGLSLShader* rhs) {
            return lhs->mTimeElapsed < rhs->mTimeElapsed;
        });

        auto& stats = statsv.as_object();
        auto shadersit = stats.emplace("shaders", boost::json::array_kind).first;
        auto& shaders = shadersit->value().as_array();
        bool unbound = false;
        for (auto ptr : sorted)
        {
            if (ptr->mBinds == 0)
            {
                unbound = true;
            }
            else
            {
                auto& shaderit = shaders.emplace_back(boost::json::object_kind);
                ptr->dumpStats(shaderit.as_object());
            }
        }

        constexpr float mega = 1'000'000.f;
        float totalTimeMs = sTotalTimeElapsed / mega;
        LL_INFOS() << "-----------------------------------" << LL_ENDL;
        LL_INFOS() << "Total rendering time: " << llformat("%.4f ms", totalTimeMs) << LL_ENDL;
        LL_INFOS() << "Total samples drawn: " << llformat("%.4f million", sTotalSamplesDrawn / mega) << LL_ENDL;
        LL_INFOS() << "Total triangles drawn: " << llformat("%.3f million", sTotalTrianglesDrawn / mega) << LL_ENDL;
        LL_INFOS() << "-----------------------------------" << LL_ENDL;
        auto totalsit = stats.emplace("totals", boost::json::object_kind).first;
        auto& totals = totalsit->value().as_object();
        totals.emplace("time", totalTimeMs / 1000.0);
        totals.emplace("binds", sTotalBinds);
        totals.emplace("samples", sTotalSamplesDrawn);
        totals.emplace("triangles", sTotalTrianglesDrawn);

        auto unusedit = stats.emplace("unused", boost::json::array_kind).first;
        auto& unused = unusedit->value().as_array();
        if (unbound)
        {
            LL_INFOS() << "The following shaders were unused: " << LL_ENDL;
            for (auto ptr : sorted)
            {
                if (ptr->mBinds == 0)
                {
                    LL_INFOS() << ptr->mName << LL_ENDL;
                    unused.emplace_back(ptr->mName);
                }
            }
        }
    }
}

void LLGLSLShader::clearStats()
{
    mTrianglesDrawn = 0;
    mTimeElapsed = 0;
    mSamplesDrawn = 0;
    mBinds = 0;
}

void LLGLSLShader::dumpStats(boost::json::object& stats)
{
    stats.emplace("name", mName);
    auto filesit = stats.emplace("files", boost::json::array_kind).first;
    auto& files = filesit->value().as_array();
    LL_INFOS() << "=============================================" << LL_ENDL;
    LL_INFOS() << mName << LL_ENDL;
    for (U32 i = 0; i < mShaderFiles.size(); ++i)
    {
        LL_INFOS() << mShaderFiles[i].first << LL_ENDL;
        files.emplace_back(mShaderFiles[i].first);
    }
    LL_INFOS() << "=============================================" << LL_ENDL;

    constexpr float  mega = 1'000'000.f;
    constexpr double giga = 1'000'000'000.0;
    const F32 ms = mTimeElapsed / mega;
    const F32 seconds = ms / 1000.f;

    const F32 pct_tris = (sTotalTrianglesDrawn > 0)
        ? (static_cast<F32>(mTrianglesDrawn) / static_cast<F32>(sTotalTrianglesDrawn) * 100.f)
        : 0.f;
    const F32 tris_sec = (seconds > 0.f)
        ? (static_cast<F32>(mTrianglesDrawn / mega) / seconds)
        : 0.f;

    const F32 pct_samples = (sTotalSamplesDrawn > 0)
        ? (static_cast<F32>(static_cast<F64>(mSamplesDrawn) / static_cast<F64>(sTotalSamplesDrawn)) * 100.f)
        : 0.f;
    const F32 samples_sec = (seconds > 0.f)
        ? (static_cast<F32>(mSamplesDrawn / giga) / seconds)
        : 0.f;

    const F32 pct_binds = (sTotalBinds > 0)
        ? (static_cast<F32>(mBinds) / static_cast<F32>(sTotalBinds) * 100.f)
        : 0.f;
    const F32 pct_time = (sTotalTimeElapsed > 0)
        ? (static_cast<F32>(static_cast<F64>(mTimeElapsed) / static_cast<F64>(sTotalTimeElapsed)) * 100.f)
        : 0.f;

    LL_INFOS() << "Triangles Drawn: " << mTrianglesDrawn << " " << llformat("(%.2f pct of total, %.3f million/sec)", pct_tris, tris_sec) << LL_ENDL;
    LL_INFOS() << "Binds: " << mBinds << " " << llformat("(%.2f pct of total)", pct_binds) << LL_ENDL;
    LL_INFOS() << "SamplesDrawn: " << mSamplesDrawn << " " << llformat("(%.2f pct of total, %.3f billion/sec)", pct_samples, samples_sec) << LL_ENDL;
    LL_INFOS() << "Time Elapsed: " << mTimeElapsed << " " << llformat("(%.2f pct of total, %.5f ms)\n", pct_time, ms) << LL_ENDL;
    stats.emplace("time", seconds);
    stats.emplace("binds", mBinds);
    stats.emplace("samples", mSamplesDrawn);
    stats.emplace("triangles", mTrianglesDrawn);
}

//static
void LLGLSLShader::startProfile()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    if (sProfileEnabled && sCurBoundShaderPtr)
    {
        sCurBoundShaderPtr->placeProfileQuery();
    }

}

//static
void LLGLSLShader::stopProfile()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    if (sProfileEnabled && sCurBoundShaderPtr)
    {
        sCurBoundShaderPtr->unbind();
    }
}

void LLGLSLShader::placeProfileQuery(bool for_runtime)
{
    if (sProfileEnabled || for_runtime)
    {
        if (mTimerQuery == 0)
        {
            glGenQueries(1, &mSamplesQuery);
            glGenQueries(1, &mTimerQuery);
            glGenQueries(1, &mPrimitivesQuery);
        }

        glBeginQuery(GL_TIME_ELAPSED, mTimerQuery);

        if (!for_runtime)
        {
            glBeginQuery(GL_SAMPLES_PASSED, mSamplesQuery);
            glBeginQuery(GL_PRIMITIVES_GENERATED, mPrimitivesQuery);
        }
    }
}

bool LLGLSLShader::readProfileQuery(bool for_runtime, bool force_read)
{
    if ((sProfileEnabled || for_runtime) && sCanProfile)
    {
        if (!mProfilePending)
        {
            glEndQuery(GL_TIME_ELAPSED);
            if (!for_runtime)
            {
                glEndQuery(GL_SAMPLES_PASSED);
                glEndQuery(GL_PRIMITIVES_GENERATED);
            }
            mProfilePending = for_runtime;
        }

        if (mProfilePending && for_runtime && !force_read)
        {
            GLuint64 result = 0;
            glGetQueryObjectui64v(mTimerQuery, GL_QUERY_RESULT_AVAILABLE, &result);

            if (result != GL_TRUE)
            {
                return false;
            }
        }

        GLuint64 time_elapsed = 0;
        glGetQueryObjectui64v(mTimerQuery, GL_QUERY_RESULT, &time_elapsed);
        mTimeElapsed += time_elapsed;
        mProfilePending = false;

        if (!for_runtime)
        {
            GLuint64 samples_passed = 0;
            glGetQueryObjectui64v(mSamplesQuery, GL_QUERY_RESULT, &samples_passed);

            GLuint64 primitives_generated = 0;
            glGetQueryObjectui64v(mPrimitivesQuery, GL_QUERY_RESULT, &primitives_generated);
            sTotalTimeElapsed += time_elapsed;

            sTotalSamplesDrawn += samples_passed;
            mSamplesDrawn += samples_passed;

            U32 tri_count = (U32)primitives_generated / 3;

            mTrianglesDrawn += tri_count;
            sTotalTrianglesDrawn += tri_count;

            sTotalBinds++;
            mBinds++;
        }
    }

    return true;
}



LLGLSLShader::LLGLSLShader()
    : mLightHash(0),
    mProgramObject(0),
    mAttributeMask(0),
    mTotalUniformSize(0),
    mActiveTextureChannels(0),
    mShaderLevel(0),
    mShaderGroup(SG_DEFAULT),
    mUniformsDirty(false),
    mFeatures(),
    mTimerQuery(0),
    mSamplesQuery(0),
    mPrimitivesQuery(0),
    mTimeElapsed(0),
    mTrianglesDrawn(0),
    mSamplesDrawn(0),
    mBinds(0)
{
    for (U32 i = 0; i < LLRender::NUM_MATRIX_MODES; ++i)
    {
        mMatHash[i] = 0;
    }
}

LLGLSLShader::~LLGLSLShader()
{
    if (gGLManager.mInited)
    {
        unloadInternal();
    }
    else if (sCurBoundShaderPtr == this)
    {
        sCurBoundShader = 0;
        sCurBoundShaderPtr = nullptr;
    }
}

void LLGLSLShader::unload()
{
    mShaderFiles.clear();
    mDefines.clear();
    mFeatures = LLShaderFeatures();

    unloadInternal();
}

void LLGLSLShader::unloadInternal()
{
    if (sCurBoundShaderPtr == this || (mProgramObject != 0 && sCurBoundShader == mProgramObject))
    {
        if (sCurBoundShader != 0)
        {
            unbind();
        }
        else
        {
            sCurBoundShaderPtr = nullptr;
        }
    }

    sInstances.erase(this);

    stop_glerror();
    mAttribute.clear();
    mTexture.clear();
    mUniform.clear();
    mUniformMap.clear();
    mValueVec.clear();
    mValueVecValid.clear();
    mValue.clear();

    if (mProgramObject)
    {
        GLuint obj[1024];
        GLsizei count = 0;
        glGetAttachedShaders(mProgramObject, 1024, &count, obj);

        for (GLsizei i = 0; i < count; i++)
        {
            glDetachShader(mProgramObject, obj[i]);
        }

        for (GLsizei i = 0; i < count; i++)
        {
            if (glIsShader(obj[i]))
            {
                glDeleteShader(obj[i]);
            }
        }

        glDeleteProgram(mProgramObject);

        mProgramObject = 0;
    }
    mHasRiggedBindless = false;
    mProfilePending = false;

    deleteQueryIfValid(mTimerQuery);
    deleteQueryIfValid(mSamplesQuery);
    deleteQueryIfValid(mPrimitivesQuery);

    stop_glerror();
}

bool LLGLSLShader::createShader()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    while (true)
    {
        unloadInternal();

        const ShaderAttemptResult result = createShaderAttempt(*this);
        if (result == ShaderAttemptResult::Success)
        {
            break;
        }

        if (result == ShaderAttemptResult::RetryableFailure)
        {
            LL_SHADER_LOADING_WARNS() << "Failed to link shader: " << mName << LL_ENDL;
            if (mShaderLevel > 0)
            {
                LL_SHADER_LOADING_WARNS() << "Failed to link using shader level " << mShaderLevel
                                          << " trying again using shader level " << (mShaderLevel - 1) << LL_ENDL;
                --mShaderLevel;

                // Drain error queue before trying again
                log_glerror();
                continue;
            }
        }

        unloadInternal();
        return false;
    }

    sInstances.insert(this);

    if (mFeatures.mIndexedTextureChannels > 0)
    {
        configureIndexedTextureChannels(*this);
    }

    logActiveTextureChannels(*this);

#if LL_PROFILER_ENABLE_RENDER_DOC
    setLabel(mName.c_str());
#endif

    return true;
}

bool LLGLSLShader::attachVertexObject(std::string object_path)
{
    if (mUsingBinaryProgram)
    {
        return true;
    }

    const auto& vertex_objects = LLShaderMgr::instance()->mVertexShaderObjects;
    const auto iter = vertex_objects.find(object_path);
    if (iter != vertex_objects.end())
    {
        stop_glerror();
        glAttachShader(mProgramObject, iter->second);
        stop_glerror();
        return true;
    }

    LL_SHADER_LOADING_WARNS() << "Attempting to attach shader object: '" << object_path << "' that hasn't been compiled." << LL_ENDL;
    return false;
}

bool LLGLSLShader::attachFragmentObject(std::string object_path)
{
    if (mUsingBinaryProgram)
    {
        return true;
    }

    const auto& fragment_objects = LLShaderMgr::instance()->mFragmentShaderObjects;
    const auto iter = fragment_objects.find(object_path);
    if (iter != fragment_objects.end())
    {
        stop_glerror();
        glAttachShader(mProgramObject, iter->second);
        stop_glerror();
        return true;
    }

    LL_SHADER_LOADING_WARNS() << "Attempting to attach shader object: '" << object_path << "' that hasn't been compiled." << LL_ENDL;
    return false;
}

void LLGLSLShader::attachObject(GLuint object)
{
    if (mUsingBinaryProgram)
    {
        return;
    }

    if (object != 0)
    {
        stop_glerror();
        glAttachShader(mProgramObject, object);
        stop_glerror();
    }
    else
    {
        LL_SHADER_LOADING_WARNS() << "Attempting to attach non existing shader object. " << LL_ENDL;
    }
}

void LLGLSLShader::attachObjects(GLuint* objects, S32 count)
{
    if(mUsingBinaryProgram)
        return;

    for (S32 i = 0; i < count; i++)
    {
        attachObject(objects[i]);
    }
}

bool LLGLSLShader::mapAttributes()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    bool res = true;
    if (!mUsingBinaryProgram)
    {
        //before linking, make sure reserved attributes always have consistent locations
        for (U32 i = 0; i < LLShaderMgr::instance()->mReservedAttribs.size(); i++)
        {
            const char* name = LLShaderMgr::instance()->mReservedAttribs[i].c_str();
            glBindAttribLocation(mProgramObject, i, (const GLchar*)name);
        }

        //link the program
        res = link();
    }

    mAttribute.clear();
#if LL_RELEASE_WITH_DEBUG_INFO
    mAttribute.resize(LLShaderMgr::instance()->mReservedAttribs.size(), { -1, nullptr });
#else
    mAttribute.resize(LLShaderMgr::instance()->mReservedAttribs.size(), -1);
#endif

    if (res)
    { //read back channel locations

        mAttributeMask = 0;

        //read back reserved channels first
        for (U32 i = 0; i < LLShaderMgr::instance()->mReservedAttribs.size(); i++)
        {
            const char* name = LLShaderMgr::instance()->mReservedAttribs[i].c_str();
            S32 index = glGetAttribLocation(mProgramObject, (const GLchar*)name);
            if (index != -1)
            {
#if LL_RELEASE_WITH_DEBUG_INFO
                mAttribute[i] = { index, name };
#else
                mAttribute[i] = index;
#endif
                mAttributeMask |= 1 << i;
                LL_DEBUGS("ShaderUniform") << "Attribute " << name << " assigned to channel " << index << LL_ENDL;
            }
        }

        return true;
    }

    return false;
}

void LLGLSLShader::mapUniform(GLint index)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    if (index == -1)
    {
        return;
    }

    GLenum type = GL_NONE;
    GLsizei length = 0;
    GLint raw_size = -1;
    char name[1024];        /* Flawfinder: ignore */
    name[0] = 0;

    glGetActiveUniform(mProgramObject, index, 1024, &length, &raw_size, &type, (GLchar*)name);
    if (raw_size > 0)
    {
        const GLint component_size = raw_size * uniformComponentCount(type);
        mTotalUniformSize += component_size;
    }

    const GLint location = glGetUniformLocation(mProgramObject, name);
    if (location != -1)
    {
        // Chop off "[0]" so we can always access the first element
        // of an array by the array name
        char* is_array = strstr(name, "[0]");
        if (is_array)
        {
            is_array[0] = 0;
        }

        LLStaticHashedString hashedName(name);
        mUniformMap[hashedName] = location;

        LL_DEBUGS("ShaderUniform") << "Uniform " << name << " is at location " << location << LL_ENDL;

        if (static_cast<U32>(location) < static_cast<U32>(kMaxFlatUniformLocations))
        {
            const size_t needed = static_cast<size_t>(location) + 1;
            if (needed > mValueVec.size())
            {
                mValueVec.resize(needed);
                mValueVecValid.resize(needed, 0u);
            }
        }

        registerReservedUniform(*this, name, location, type, raw_size);
    }
}

void LLGLSLShader::clearPermutations()
{
    mDefines.clear();
}

void LLGLSLShader::addPermutation(std::string name, std::string value)
{
    mDefines[name] = value;
}

void LLGLSLShader::addConstant(const LLGLSLShader::eShaderConsts shader_const)
{
    addPermutation(gShaderConstsKey[shader_const], gShaderConstsVal[shader_const]);
}

void LLGLSLShader::removePermutation(std::string name)
{
    mDefines.erase(name);
}

GLint LLGLSLShader::mapUniformTextureChannel(GLint location, GLenum type, GLint size)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    if ((type >= GL_SAMPLER_1D && type <= GL_SAMPLER_2D_RECT_SHADOW) ||
        type == GL_SAMPLER_2D_MULTISAMPLE ||
        type == GL_SAMPLER_CUBE_MAP_ARRAY)
    {   //this here is a texture
        GLint ret = mActiveTextureChannels;
        if (size == 1)
        {
            glUniform1i(location, mActiveTextureChannels);
            mActiveTextureChannels++;
        }
        else
        {
            //is array of textures, make sequential after this texture
            GLint channel[16]; // <=== only support up to 16 texture channels
            llassert(size <= 16);
            size = llmin(size, 16);
            for (int i = 0; i < size; ++i)
            {
                channel[i] = mActiveTextureChannels++;
            }
            glUniform1iv(location, size, channel);
        }

        return ret;
    }
    return -1;
}

bool LLGLSLShader::mapUniforms()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    mTotalUniformSize = 0;
    mActiveTextureChannels = 0;
    mUniform.clear();
    mUniformMap.clear();
    mTexture.clear();
    mValueVec.clear();
    mValueVecValid.clear();
    mValue.clear();

    const size_t reserved_count = LLShaderMgr::instance()->mReservedUniforms.size();
    mUniform.resize(reserved_count, -1);
    mTexture.resize(reserved_count, -1);

    bind();

    GLint active_count = 0;
    glGetProgramiv(mProgramObject, GL_ACTIVE_UNIFORMS, &active_count);

    if (active_count > 0)
    {
        std::vector<U8> mapped(static_cast<size_t>(active_count), 0);
        prioritizeDiffuseMapUniforms(*this, active_count, mapped);

        for (S32 i = 0; i < active_count; ++i)
        {
            if (!mapped[static_cast<size_t>(i)])
            {
                mapUniform(i);
            }
        }
    }

    bindUniformBlocks(*this);

    unbind();

    LL_DEBUGS("ShaderUniform") << "Total Uniform Size: " << mTotalUniformSize << LL_ENDL;
    return true;
}


bool LLGLSLShader::link(bool suppress_errors)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    bool success = LLShaderMgr::instance()->linkProgramObject(mProgramObject, suppress_errors);

    if (!success && !suppress_errors)
    {
        LLShaderMgr::instance()->dumpObjectLog(mProgramObject, !success, mName);
    }

    if (success)
    {
        LLShaderMgr::instance()->saveCachedProgramBinary(this);
    }

    return success;
}

void LLGLSLShader::bind()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    llassert_always(mProgramObject != 0);

    if (sCurBoundShader != mProgramObject)  // Don't re-bind current shader
    {
        gGL.flush();
        if (sCurBoundShaderPtr)
        {
            sCurBoundShaderPtr->readProfileQuery();
        }
        LLVertexBuffer::unbind();
        glUseProgram(mProgramObject);
        sCurBoundShader = mProgramObject;
        sCurBoundShaderPtr = this;
        placeProfileQuery();
        LLVertexBuffer::setupClientArrays(mAttributeMask);
    }

    if (mUniformsDirty)
    {
        gGL.flush();
        LLShaderMgr::instance()->updateShaderUniforms(this);
        mUniformsDirty = false;
    }

    llassert_always(sCurBoundShaderPtr != nullptr);
    llassert_always(sCurBoundShader == mProgramObject);
}

void LLGLSLShader::bind(U8 variant)
{
    llassert_always(mGLTFVariants.size() == LLGLSLShader::NUM_GLTF_VARIANTS);
    llassert_always(variant < LLGLSLShader::NUM_GLTF_VARIANTS);
    mGLTFVariants[variant].bind();
}

void LLGLSLShader::bind(bool rigged)
{
    if (rigged)
    {
        llassert_always(mRiggedVariant);
        mRiggedVariant->bind();
    }
    else
    {
        bind();
    }
}

void LLGLSLShader::unbind(void)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    if (sCurBoundShader == 0)
    {
        return;
    }
    gGL.flush();
    LLVertexBuffer::unbind();

    if (sCurBoundShaderPtr)
    {
        sCurBoundShaderPtr->readProfileQuery();
    }

    glUseProgram(0);
    sCurBoundShader = 0;
    sCurBoundShaderPtr = nullptr;
}

S32 LLGLSLShader::bindTexture(const std::string& uniform, LLTexture* texture, LLTexUnit::eTextureType mode)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 reserved_index = findReservedUniformIndex(*this, uniform);
    if (reserved_index < 0)
    {
        return -1;
    }

    return bindTexture(reserved_index, texture, mode);
}

S32 LLGLSLShader::bindTexture(S32 uniform, LLTexture* texture, LLTexUnit::eTextureType mode)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 channel = resolveTextureChannel(*this, uniform);
    if (channel > -1)
    {
        gGL.getTexUnit(channel)->bindFast(texture);
    }

    return channel;
}

S32 LLGLSLShader::bindTexture(S32 uniform, LLRenderTarget* texture, bool depth, LLTexUnit::eTextureFilterOptions mode, U32 index)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 channel = resolveTextureChannel(*this, uniform);
    if (channel > -1)
    {
        if (depth)
        {
            gGL.getTexUnit(channel)->bind(texture, true);
        }
        else
        {
            const bool has_mips = mode == LLTexUnit::TFO_TRILINEAR || mode == LLTexUnit::TFO_ANISOTROPIC;
            gGL.getTexUnit(channel)->bindManual(texture->getUsage(), texture->getTexture(index), has_mips);
        }

        gGL.getTexUnit(channel)->setTextureFilteringOption(mode);
    }

    return channel;
}

S32 LLGLSLShader::bindTexture(const std::string& uniform, LLRenderTarget* texture, bool depth, LLTexUnit::eTextureFilterOptions mode)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 reserved_index = findReservedUniformIndex(*this, uniform);
    if (reserved_index < 0)
    {
        return -1;
    }

    return bindTexture(reserved_index, texture, depth, mode);
}

S32 LLGLSLShader::unbindTexture(const std::string& uniform, LLTexUnit::eTextureType mode)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 reserved_index = findReservedUniformIndex(*this, uniform);
    if (reserved_index < 0)
    {
        return -1;
    }

    return unbindTexture(reserved_index, mode);
}

S32 LLGLSLShader::unbindTexture(S32 uniform, LLTexUnit::eTextureType mode)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 channel = resolveTextureChannel(*this, uniform);
    if (channel > -1)
    {
        gGL.getTexUnit(channel)->unbindFast(mode);
    }

    return channel;
}

S32 LLGLSLShader::getTextureChannel(S32 uniform) const
{
    return resolveTextureChannel(*this, uniform);
}

S32 LLGLSLShader::enableTexture(S32 uniform, LLTexUnit::eTextureType mode)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 index = resolveTextureChannel(*this, uniform);
    if (index != -1)
    {
        gGL.getTexUnit(index)->activate();
        gGL.getTexUnit(index)->enable(mode);
    }
    return index;
}

S32 LLGLSLShader::disableTexture(S32 uniform, LLTexUnit::eTextureType mode)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    const S32 index = resolveTextureChannel(*this, uniform);
    if (index < 0)
    {
        // Invalid texture index - nothing to disable
        return index;
    }

    LLTexUnit* tex_unit = gGL.getTexUnit(index);
    if (!tex_unit)
    {
        // Invalid texture unit
        LL_WARNS_ONCE("Shader") << "Invalid texture unit at index: " << index << LL_ENDL;
        return index;
    }

    LLTexUnit::eTextureType curr_type = tex_unit->getCurrType();
    if (curr_type != LLTexUnit::TT_NONE)
    {
        if (gDebugGL && curr_type != mode)
        {
            if (gDebugSession)
            {
                gFailLog << "Texture channel " << index << " texture type corrupted. Expected: " << mode << ", Found: " << curr_type << std::endl;
                ll_fail("LLGLSLShader::disableTexture failed");
            }
            else
            {
                LL_ERRS() << "Texture channel " << index << " texture type corrupted. Expected: " << mode << ", Found: " << curr_type << LL_ENDL;
            }
        }
        tex_unit->disable();
    }

    return index;
}

void LLGLSLShader::uniform1i(U32 index, GLint x)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    setCachedIntUniform(*this, loc, static_cast<U32>(x), 0u, 0u, 0u, false, [loc, x]() {
        glUniform1i(loc, x);
    });
}

void LLGLSLShader::uniform1f(U32 index, GLfloat x)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    setCachedUniform(*this, loc, LLVector4(x, 0.f, 0.f, 0.f), false, [loc, x]() {
        glUniform1f(loc, x);
    });
}

void LLGLSLShader::fastUniform1f(U32 index, GLfloat x)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);
    llassert(mProgramObject);
    llassert(index < mUniform.size());
    llassert(mUniform[index] >= 0);
    glUniform1f(mUniform[index], x);
}

void LLGLSLShader::uniform2f(U32 index, GLfloat x, GLfloat y)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    setCachedUniform(*this, loc, LLVector4(x, y, 0.f, 0.f), false, [loc, x, y]() {
        glUniform2f(loc, x, y);
    });
}

void LLGLSLShader::uniform3f(U32 index, GLfloat x, GLfloat y, GLfloat z)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    setCachedUniform(*this, loc, LLVector4(x, y, z, 0.f), false, [loc, x, y, z]() {
        glUniform3f(loc, x, y, z);
    });
}

void LLGLSLShader::uniform4f(U32 index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    setCachedUniform(*this, loc, LLVector4(x, y, z, w), false, [loc, x, y, z, w]() {
        glUniform4f(loc, x, y, z, w);
    });
}

void LLGLSLShader::uniform1iv(U32 index, U32 count, const GLint* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedIntUniform(*this, loc, static_cast<U32>(v[0]), 0u, 0u, 0u, count != 1, [loc, count, v]() {
        glUniform1iv(loc, count, v);
    });
}

void LLGLSLShader::uniform4iv(U32 index, U32 count, const GLint* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedIntUniform(*this, loc,
                        static_cast<U32>(v[0]), static_cast<U32>(v[1]),
                        static_cast<U32>(v[2]), static_cast<U32>(v[3]),
                        count != 1,
                        [loc, count, v]() { glUniform4iv(loc, count, v); });
}

void LLGLSLShader::uniform1fv(U32 index, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v[0], 0.f, 0.f, 0.f), count != 1, [loc, count, v]() {
        glUniform1fv(loc, count, v);
    });
}

void LLGLSLShader::uniform2fv(U32 index, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v[0], v[1], 0.f, 0.f), count != 1, [loc, count, v]() {
        glUniform2fv(loc, count, v);
    });
}

void LLGLSLShader::uniform3fv(U32 index, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v[0], v[1], v[2], 0.f), count != 1, [loc, count, v]() {
        glUniform3fv(loc, count, v);
    });
}

void LLGLSLShader::uniform4fv(U32 index, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v[0], v[1], v[2], v[3]), count != 1, [loc, count, v]() {
        glUniform4fv(loc, count, v);
    });
}

void LLGLSLShader::uniform4uiv(U32 index, U32 count, const GLuint* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedIntUniform(*this, loc,
                        static_cast<U32>(v[0]), static_cast<U32>(v[1]),
                        static_cast<U32>(v[2]), static_cast<U32>(v[3]),
                        count != 1,
                        [loc, count, v]() { glUniform4uiv(loc, count, v); });
}

void LLGLSLShader::uniformMatrix2fv(U32 index, U32 count, GLboolean transpose, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc >= 0 && count > 0 && v != nullptr)
    {
        glUniformMatrix2fv(loc, count, transpose, v);
    }
}

void LLGLSLShader::uniformMatrix3fv(U32 index, U32 count, GLboolean transpose, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc >= 0 && count > 0 && v != nullptr)
    {
        glUniformMatrix3fv(loc, count, transpose, v);
    }
}

void LLGLSLShader::uniformMatrix3x4fv(U32 index, U32 count, GLboolean transpose, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc >= 0 && count > 0 && v != nullptr)
    {
        glUniformMatrix3x4fv(loc, count, transpose, v);
    }
}

void LLGLSLShader::uniformMatrix4fv(U32 index, U32 count, GLboolean transpose, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    llassert(sCurBoundShaderPtr == this);

    const GLint loc = resolveUniformLocation(*this, index);
    if (loc >= 0 && count > 0 && v != nullptr)
    {
        glUniformMatrix4fv(loc, count, transpose, v);
    }
}

GLint LLGLSLShader::getUniformLocation(const LLStaticHashedString& uniform)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    GLint ret = -1;
    if (mProgramObject)
    {
        LLStaticStringTable<GLint>::iterator iter = mUniformMap.find(uniform);
        if (iter != mUniformMap.end())
        {
            if (gDebugGL)
            {
                stop_glerror();
                if (iter->second != glGetUniformLocation(mProgramObject, uniform.String().c_str()))
                {
                    LL_ERRS() << "Uniform does not match." << LL_ENDL;
                }
                stop_glerror();
            }
            ret = iter->second;
        }
    }

    return ret;
}

GLint LLGLSLShader::getUniformLocation(U32 index)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    GLint ret = -1;
    if (mProgramObject)
    {
        if (index >= mUniform.size())
        {
            LL_WARNS_ONCE("Shader") << "Uniform index " << index << " out of bounds " << (S32)mUniform.size() << LL_ENDL;
            return ret;
        }
        return mUniform[index];
    }

    return ret;
}

GLint LLGLSLShader::getAttribLocation(U32 attrib)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;

    if (attrib < mAttribute.size())
    {
        return mAttribute[attrib];
    }
    else
    {
        return -1;
    }
}

void LLGLSLShader::uniform1i(const LLStaticHashedString& uniform, GLint v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    setCachedIntUniform(*this, loc, static_cast<U32>(v), 0u, 0u, 0u, false, [loc, v]() {
        glUniform1i(loc, v);
    });
}

void LLGLSLShader::uniform1iv(const LLStaticHashedString& uniform, U32 count, const GLint* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedIntUniform(*this, loc, static_cast<U32>(v[0]), 0u, 0u, 0u, count != 1, [loc, count, v]() {
        glUniform1iv(loc, count, v);
    });
}

void LLGLSLShader::uniform4iv(const LLStaticHashedString& uniform, U32 count, const GLint* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedIntUniform(*this, loc,
                        static_cast<U32>(v[0]), static_cast<U32>(v[1]),
                        static_cast<U32>(v[2]), static_cast<U32>(v[3]),
                        count != 1,
                        [loc, count, v]() { glUniform4iv(loc, count, v); });
}

void LLGLSLShader::uniform2i(const LLStaticHashedString& uniform, GLint i, GLint j)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    setCachedIntUniform(*this, loc, static_cast<U32>(i), static_cast<U32>(j), 0u, 0u, false, [loc, i, j]() {
        glUniform2i(loc, i, j);
    });
}

void LLGLSLShader::uniform1f(const LLStaticHashedString& uniform, GLfloat v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    setCachedUniform(*this, loc, LLVector4(v, 0.f, 0.f, 0.f), false, [loc, v]() {
        glUniform1f(loc, v);
    });
}

void LLGLSLShader::uniform2f(const LLStaticHashedString& uniform, GLfloat x, GLfloat y)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    setCachedUniform(*this, loc, LLVector4(x, y, 0.f, 0.f), false, [loc, x, y]() {
        glUniform2f(loc, x, y);
    });
}

void LLGLSLShader::uniform3f(const LLStaticHashedString& uniform, GLfloat x, GLfloat y, GLfloat z)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    setCachedUniform(*this, loc, LLVector4(x, y, z, 0.f), false, [loc, x, y, z]() {
        glUniform3f(loc, x, y, z);
    });
}

void LLGLSLShader::uniform4f(const LLStaticHashedString& uniform, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    setCachedUniform(*this, loc, LLVector4(x, y, z, w), false, [loc, x, y, z, w]() {
        glUniform4f(loc, x, y, z, w);
    });
}

void LLGLSLShader::uniform1fv(const LLStaticHashedString& uniform, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v[0], 0.f, 0.f, 0.f), count != 1, [loc, count, v]() {
        glUniform1fv(loc, count, v);
    });
}

void LLGLSLShader::uniform2fv(const LLStaticHashedString& uniform, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v[0], v[1], 0.f, 0.f), count != 1, [loc, count, v]() {
        glUniform2fv(loc, count, v);
    });
}

void LLGLSLShader::uniform3fv(const LLStaticHashedString& uniform, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v[0], v[1], v[2], 0.f), count != 1, [loc, count, v]() {
        glUniform3fv(loc, count, v);
    });
}

void LLGLSLShader::uniform4fv(const LLStaticHashedString& uniform, U32 count, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedUniform(*this, loc, LLVector4(v), count != 1, [loc, count, v]() {
        glUniform4fv(loc, count, v);
    });
}

void LLGLSLShader::uniform4uiv(const LLStaticHashedString& uniform, U32 count, const GLuint* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint loc = getUniformLocation(uniform);
    if (loc < 0 || count == 0 || v == nullptr)
    {
        return;
    }

    setCachedIntUniform(*this, loc,
                        static_cast<U32>(v[0]), static_cast<U32>(v[1]),
                        static_cast<U32>(v[2]), static_cast<U32>(v[3]),
                        count != 1,
                        [loc, count, v]() { glUniform4uiv(loc, count, v); });
}

void LLGLSLShader::uniformMatrix4fv(const LLStaticHashedString& uniform, U32 count, GLboolean transpose, const GLfloat* v)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    const GLint location = getUniformLocation(uniform);

    if (location >= 0 && count > 0 && v != nullptr)
    {
        stop_glerror();
        glUniformMatrix4fv(location, count, transpose, v);
        stop_glerror();
    }
}

void LLGLSLShader::vertexAttrib4f(U32 index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    if (index < mAttribute.size() && mAttribute[index] >= 0)
    {
        glVertexAttrib4f(mAttribute[index], x, y, z, w);
    }
}

void LLGLSLShader::vertexAttrib4fv(U32 index, GLfloat* v)
{
    if (index < mAttribute.size() && mAttribute[index] >= 0)
    {
        glVertexAttrib4fv(mAttribute[index], v);
    }
}

void LLGLSLShader::setMinimumAlpha(F32 minimum)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    gGL.flush();
    uniform1f(LLShaderMgr::MINIMUM_ALPHA, minimum);
}

void LLShaderUniforms::apply(LLGLSLShader* shader)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_SHADER;
    for (auto& uniform : mIntegers)
    {
        shader->uniform1i(uniform.mUniform, uniform.mValue);
    }

    for (auto& uniform : mFloats)
    {
        shader->uniform1f(uniform.mUniform, uniform.mValue);
    }

    for (auto& uniform : mVectors)
    {
        shader->uniform4fv(uniform.mUniform, 1, uniform.mValue.mV);
    }

    for (auto& uniform : mVector3s)
    {
        shader->uniform3fv(uniform.mUniform, 1, uniform.mValue.mV);
    }
}

LLUUID LLGLSLShader::hash()
{
    HBXXH128 hash_obj;
    static constexpr U32 SHADER_CACHE_SALT = 5;
    hash_obj.update(&SHADER_CACHE_SALT, sizeof(SHADER_CACHE_SALT));
    hash_obj.update(mName);
    hash_obj.update(&mShaderGroup, sizeof(mShaderGroup));
    hash_obj.update(&mShaderLevel, sizeof(mShaderLevel));
    for (const auto& shdr_pair : mShaderFiles)
    {
        hash_obj.update(shdr_pair.first);
        hash_obj.update(&shdr_pair.second, sizeof(GLenum));
    }
    for (const auto& define_pair : mDefines)
    {
        hash_obj.update(define_pair.first);
        hash_obj.update(define_pair.second);

    }
    for (const auto& define_pair : LLGLSLShader::sGlobalDefines)
    {
        hash_obj.update(define_pair.first);
        hash_obj.update(define_pair.second);

    }
    hashShaderFeatures(hash_obj, mFeatures);
    hash_obj.update(gGLManager.mGLVendor);
    hash_obj.update(gGLManager.mGLRenderer);
    hash_obj.update(gGLManager.mGLVersionString);
    static const std::string sShaderCacheSalt("bella-firestorm-r32");
    hash_obj.update(sShaderCacheSalt);
    return hash_obj.digest();
}

#if LL_PROFILER_ENABLE_RENDER_DOC
void LLGLSLShader::setLabel(const char* label) {
    LL_LABEL_OBJECT_GL(GL_PROGRAM, mProgramObject, strlen(label), label);
}
#endif
