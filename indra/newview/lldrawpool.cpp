/**
 * @file lldrawpool.cpp
 * @brief LLDrawPool class implementation
 *
 * $LicenseInfo:firstyear=2002&license=viewerlgpl$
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

#include "llviewerprecompiledheaders.h"

#include "lldrawpool.h"
#include "llrender.h"
#include "llfasttimer.h"
#include "llviewercontrol.h"

#include "lldrawable.h"
#include "lldrawpoolalpha.h"
#include "lldrawpoolavatar.h"
#include "lldrawpoolbump.h"
#include "lldrawpoolmaterials.h"
#include "lldrawpoolpbropaque.h"
#include "lldrawpoolsimple.h"
#include "lldrawpoolsky.h"
#include "lldrawpooltree.h"
#include "lldrawpoolterrain.h"
#include "lldrawpoolwater.h"
#include "lldrawpoolwaterexclusion.h"
#include "llface.h"
#include "llviewerobjectlist.h" // For debug listing.
#include "pipeline.h"
#include "llspatialpartition.h"
#include "llviewercamera.h"
#include "lldrawpoolwlsky.h"
#include "llglslshader.h"
#include "llglcommonfunc.h"
#include "llvoavatar.h"
#include "llviewershadermgr.h"

#include <functional>
#include <type_traits>

S32 LLDrawPool::sNumDrawPools = 0;

//=============================
// Draw Pool Implementation
//=============================
LLDrawPool *LLDrawPool::createPool(const U32 type, LLViewerTexture *tex0)
{
    LLDrawPool *poolp = nullptr;
    switch (type)
    {
    case POOL_SIMPLE:
        poolp = new LLDrawPoolSimple();
        break;
    case POOL_GRASS:
        poolp = new LLDrawPoolGrass();
        break;
    case POOL_ALPHA_MASK:
        poolp = new LLDrawPoolAlphaMask();
        break;
    case POOL_FULLBRIGHT_ALPHA_MASK:
        poolp = new LLDrawPoolFullbrightAlphaMask();
        break;
    case POOL_FULLBRIGHT:
        poolp = new LLDrawPoolFullbright();
        break;
    case POOL_GLOW:
        poolp = new LLDrawPoolGlow();
        break;
    case POOL_ALPHA_PRE_WATER:
        poolp = new LLDrawPoolAlpha(LLDrawPool::POOL_ALPHA_PRE_WATER);
        break;
    case POOL_ALPHA_POST_WATER:
        poolp = new LLDrawPoolAlpha(LLDrawPool::POOL_ALPHA_POST_WATER);
        break;
    case POOL_AVATAR:
    case POOL_CONTROL_AV:
        poolp = new LLDrawPoolAvatar(type);
        break;
    case POOL_TREE:
        poolp = new LLDrawPoolTree(tex0);
        break;
    case POOL_TERRAIN:
        poolp = new LLDrawPoolTerrain(tex0);
        break;
    case POOL_SKY:
        poolp = new LLDrawPoolSky();
        break;
    case POOL_VOIDWATER:
    case POOL_WATER:
        poolp = new LLDrawPoolWater();
        break;
    case POOL_BUMP:
        poolp = new LLDrawPoolBump();
        break;
    case POOL_MATERIALS:
        poolp = new LLDrawPoolMaterials();
        break;
    case POOL_WL_SKY:
        poolp = new LLDrawPoolWLSky();
        break;
    case POOL_GLTF_PBR:
        poolp = new LLDrawPoolGLTFPBR();
        break;
    case POOL_GLTF_PBR_ALPHA_MASK:
        poolp = new LLDrawPoolGLTFPBR(LLDrawPool::POOL_GLTF_PBR_ALPHA_MASK);
        break;
    case POOL_WATEREXCLUSION:
        poolp = new LLDrawPoolWaterExclusion();
        break;
    default:
        LL_ERRS() << "Unknown draw pool type!" << LL_ENDL;
        return nullptr;
    }

    llassert(poolp->mType == type);
    return poolp;
}

LLDrawPool::LLDrawPool(const U32 type)
{
    mType = type;
    sNumDrawPools++;
    mId = sNumDrawPools;
    mShaderLevel = 0;
    mSkipRender = false;
}

LLDrawPool::~LLDrawPool()
{

}

LLViewerTexture *LLDrawPool::getDebugTexture()
{
    return nullptr;
}

//virtual
void LLDrawPool::beginRenderPass( S32 pass )
{
}

//virtual
S32  LLDrawPool::getNumPasses()
{
    return 1;
}

//virtual
void LLDrawPool::beginDeferredPass(S32 pass)
{

}

//virtual
void LLDrawPool::endDeferredPass(S32 pass)
{

}

//virtual
S32 LLDrawPool::getNumDeferredPasses()
{
    return 0;
}

//virtual
void LLDrawPool::renderDeferred(S32 pass)
{

}

//virtual
void LLDrawPool::beginPostDeferredPass(S32 pass)
{

}

//virtual
void LLDrawPool::endPostDeferredPass(S32 pass)
{

}

//virtual
S32 LLDrawPool::getNumPostDeferredPasses()
{
    return 0;
}

//virtual
void LLDrawPool::renderPostDeferred(S32 pass)
{

}

//virtual
void LLDrawPool::endRenderPass( S32 pass )
{
    //make sure channel 0 is active channel
    gGL.getTexUnit(0)->activate();
}

//virtual
void LLDrawPool::beginShadowPass(S32 pass)
{

}

//virtual
void LLDrawPool::endShadowPass(S32 pass)
{

}

//virtual
S32 LLDrawPool::getNumShadowPasses()
{
    return 0;
}

//virtual
void LLDrawPool::renderShadow(S32 pass)
{

}

//=============================
// Face Pool Implementation
//=============================
LLFacePool::LLFacePool(const U32 type)
: LLDrawPool(type)
{
    resetDrawOrders();
}

LLFacePool::~LLFacePool()
{
    destroy();
}

void LLFacePool::destroy()
{
    if (!mReferences.empty())
    {
        LL_INFOS() << mReferences.size() << " references left on deletion of draw pool!" << LL_ENDL;
    }
}

void LLFacePool::dirtyTextures(const std::set<LLViewerFetchedTexture*>& textures)
{
}

void LLFacePool::enqueue(LLFace* facep)
{
    mDrawFace.push_back(facep);
}

// virtual
bool LLFacePool::addFace(LLFace *facep)
{
    addFaceReference(facep);
    return true;
}

// virtual
bool LLFacePool::removeFace(LLFace *facep)
{
    removeFaceReference(facep);

    vector_replace_with_last(mDrawFace, facep);

    return true;
}

// Not absolutely sure if we should be resetting all of the chained pools as well - djs
void LLFacePool::resetDrawOrders()
{
    mDrawFace.clear();
}

LLViewerTexture *LLFacePool::getTexture()
{
    return nullptr;
}

void LLFacePool::removeFaceReference(LLFace *facep)
{
    const S32 idx = facep->getReferenceIndex();
    if (idx != -1 && !mReferences.empty())
    {
        const S32 last = static_cast<S32>(mReferences.size()) - 1;
        if (idx != last)
        {
            LLFace *back = mReferences.back();
            mReferences[idx] = back;
            back->setReferenceIndex(idx);
        }
        mReferences.pop_back();
    }
    facep->setReferenceIndex(-1);
}

void LLFacePool::addFaceReference(LLFace *facep)
{
    if (-1 == facep->getReferenceIndex())
    {
        facep->setReferenceIndex(static_cast<S32>(mReferences.size()));
        mReferences.push_back(facep);
    }
}

void LLFacePool::pushFaceGeometry()
{
    for (LLFace* const& face : mDrawFace)
    {
        face->renderIndexed();
    }
}

bool LLFacePool::verify() const
{
    bool ok = true;

    for (const LLFace* facep : mDrawFace)
    {
        if (facep->getPool() != this)
        {
            LL_INFOS() << "Face in wrong pool!" << LL_ENDL;
            facep->printDebugInfo();
            ok = false;
        }
        else if (!facep->verify())
        {
            ok = false;
        }
    }

    return ok;
}

void LLFacePool::printDebugInfo() const
{
    LL_INFOS() << "Pool " << this << " Type: " << getType() << LL_ENDL;
}

bool LLFacePool::LLOverrideFaceColor::sOverrideFaceColor = false;

void LLFacePool::LLOverrideFaceColor::setColor(const LLColor4& color)
{
    gGL.diffuseColor4fv(color.mV);
}

void LLFacePool::LLOverrideFaceColor::setColor(const LLColor4U& color)
{
    gGL.diffuseColor4ubv(color.mV);
}

void LLFacePool::LLOverrideFaceColor::setColor(F32 r, F32 g, F32 b, F32 a)
{
    gGL.diffuseColor4f(r,g,b,a);
}


namespace
{
    inline bool ptrLess(const void* a, const void* b)
    {
        return std::less<const void*>{}(a, b);
    }

    // RAII GL_CULL_FACE toggle synced with LLGLState::sStateMap.
    // Respects enclosing LLGLDisable(GL_CULL_FACE) scopes without leaking culling enabled.
    class ScopedCullFaceState : private LLGLState
    {
    public:
        explicit ScopedCullFaceState(bool active = true)
            : LLGLState(active ? GL_CULL_FACE : 0, CURRENT_STATE)
        {
        }

        void setDoubleSided(bool double_sided)
        {
            if (!mWasEnabled)
            {
                return;
            }
            const bool want_enabled = !double_sided;
            if (want_enabled != mIsEnabled)
            {
                setEnabled(want_enabled ? ENABLED_STATE : DISABLED_STATE);
            }
        }

        ScopedCullFaceState(const ScopedCullFaceState&) = delete;
        ScopedCullFaceState& operator=(const ScopedCullFaceState&) = delete;
    };

    // Temporarily deactivates pre-skinned vertex buffer bindings on rigged fallback draws
    // so MEGA_RIGGED VBs drawn via uploadMatrixPalette bind raw unskinned attributes instead
    // of double-skinning pre-skinned buffers or reading unpopulated pre-skin slots.
    class ScopedDisableRiggedPreSkin
    {
    public:
        explicit ScopedDisableRiggedPreSkin(bool disable = true)
            : mWasActive(disable && LLVertexBuffer::isRiggedPreSkinActive())
        {
            if (mWasActive)
            {
                LLVertexBuffer::setRiggedPreSkinActive(false);
            }
        }

        ~ScopedDisableRiggedPreSkin()
        {
            if (mWasActive)
            {
                LLVertexBuffer::setRiggedPreSkinActive(true);
            }
        }

        ScopedDisableRiggedPreSkin(const ScopedDisableRiggedPreSkin&) = delete;
        ScopedDisableRiggedPreSkin& operator=(const ScopedDisableRiggedPreSkin&) = delete;

    private:
        bool mWasActive;
    };

    inline void setupTextureMatrix(const LLDrawInfo& params)
    {
        if (params.mTextureMatrix)
        {
            // Special-case texture animation for PBR batches.
            gGL.getTexUnit(0)->activate();
            gGL.matrixMode(LLRender::MM_TEXTURE);
            gGL.loadMatrix(&params.mTextureMatrix->mMatrix[0][0]);
            gPipeline.mTextureMatrixOps++;
        }
    }

    inline void teardownTextureMatrix(const LLDrawInfo& params)
    {
        if (params.mTextureMatrix)
        {
            gGL.matrixMode(LLRender::MM_TEXTURE0);
            gGL.loadIdentity();
            gGL.matrixMode(LLRender::MM_MODELVIEW);
        }
    }

    inline void submitMultiDrawIndirect(
        GLenum idx_type,
        const GLsizei* counts,
        const GLvoid* const* offsets,
        size_t idx_stride,
        GLsizei batch_n,
        S32 base_vertex = 0,
        U32 first_index_base = 0u,
        U32 base_instance = 0u)
    {
        if (batch_n <= 0)
        {
            return;
        }
        static constexpr GLsizei MAX_MDI_CMDS = 64;
        LLVertexBuffer::DrawElementsIndirectCommand cmds[MAX_MDI_CMDS];
        const size_t shift = (idx_stride == 4) ? 2 : 1;
        const GLsizei n = llmin(batch_n, MAX_MDI_CMDS);
        for (GLsizei k = 0; k < n; ++k)
        {
            cmds[k].count = static_cast<U32>(counts[k]);
            cmds[k].instanceCount = 1u;
            cmds[k].firstIndex = first_index_base + static_cast<U32>(reinterpret_cast<uintptr_t>(offsets[k]) >> shift);
            cmds[k].baseVertex = base_vertex;
            cmds[k].baseInstance = base_instance;
        }
        LLVertexBuffer::submitMultiDrawIndirect(LLRender::TRIANGLES, idx_type, cmds, static_cast<U32>(n));
    }

    struct BatchDrawState
    {
        bool matricesSynced = false;
        LLVertexBuffer* lastVb = nullptr;
        LLViewerTexture* lastTex = nullptr;
        bool lastTexKnown = false;
        size_t idxStride = 2;
        GLenum idxType = GL_UNSIGNED_SHORT;

        inline void invalidateAll()
        {
            matricesSynced = false;
            lastVb = nullptr;
            lastTexKnown = false;
        }

        inline void invalidateMatrices()
        {
            matricesSynced = false;
        }

        inline void syncTexture0(LLViewerTexture* tex)
        {
            if (!lastTexKnown || tex != lastTex)
            {
                if (tex)
                {
                    gGL.getTexUnit(0)->bindFast(tex);
                }
                else
                {
                    gGL.getTexUnit(0)->unbindFast(LLTexUnit::TT_TEXTURE);
                }
                lastTex = tex;
                lastTexKnown = true;
            }
        }

        inline void syncBuffer(LLVertexBuffer* vb)
        {
            if (vb != lastVb)
            {
                vb->setBuffer();
                const U32 num_indices = vb->getNumIndices();
                idxStride = (num_indices > 0 && vb->getIndicesSize() == num_indices * 4) ? 4 : 2;
                idxType = (idxStride == 4) ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
                lastVb = vb;
            }
        }

        inline void syncMatrix(const LLMatrix4* model_mat)
        {
            if (!matricesSynced || model_mat != gGLLastMatrix)
            {
                LLRenderPass::applyModelMatrix(model_mat);
                gGL.syncMatrices();
                matricesSynced = true;
            }
        }

        inline void syncMatrixAndBuffer(const LLMatrix4* model_mat, LLVertexBuffer* vb)
        {
            syncMatrix(model_mat);
            syncBuffer(vb);
        }

        inline void syncMatrixTexAndBuffer(const LLMatrix4* model_mat, LLViewerTexture* tex, LLVertexBuffer* vb)
        {
            syncMatrix(model_mat);
            syncTexture0(tex);
            syncBuffer(vb);
        }
    };

    template <typename Iter, typename CanBatchPred>
    inline void emitCoalescedDrawBatch(
        Iter& it,
        const Iter end,
        const LLDrawInfo* first,
        LLVertexBuffer* vb,
        size_t idx_stride,
        GLenum idx_type,
        U32 base_instance,
        const CanBatchPred& can_batch)
    {
        static constexpr GLsizei MAX_MULTI_DRAW = 64;
        GLsizei counts[MAX_MULTI_DRAW];
        const GLvoid* offsets[MAX_MULTI_DRAW];

        GLsizei batch_n = 1;
        counts[0] = static_cast<GLsizei>(first->mCount);
        offsets[0] = reinterpret_cast<const GLvoid*>(first->mOffset * idx_stride);
        U32 last_end_idx = first->mOffset + first->mCount;
        U32 min_start = first->mStart;
        U32 max_end = first->mEnd;

        while (it != end && batch_n < MAX_MULTI_DRAW)
        {
            const LLDrawInfo* next = nullptr;
            if constexpr (std::is_same_v<Iter, LLCullResult::drawinfo_iterator>)
            {
                LLDrawInfo* cand = *it;
                if (!cand || !cand->mCount)
                {
                    LLCullResult::increment_iterator(it, end);
                    continue;
                }
                if (!can_batch(cand))
                {
                    break;
                }
                LLCullResult::increment_iterator(it, end);
                next = cand;
            }
            else
            {
                const auto& kn = *it;
                if (!can_batch(kn))
                {
                    break;
                }
                ++it;
                next = kn.info;
            }

            if (next->mOffset == last_end_idx)
            {
                counts[batch_n - 1] += static_cast<GLsizei>(next->mCount);
                last_end_idx += next->mCount;
                if (next->mStart < min_start) min_start = next->mStart;
                if (next->mEnd > max_end) max_end = next->mEnd;
            }
            else
            {
                counts[batch_n] = static_cast<GLsizei>(next->mCount);
                offsets[batch_n] = reinterpret_cast<const GLvoid*>(next->mOffset * idx_stride);
                last_end_idx = next->mOffset + next->mCount;
                ++batch_n;
            }
        }

        if (batch_n == 1)
        {
            vb->drawRangeFast(LLRender::TRIANGLES, min_start, max_end, static_cast<U32>(counts[0]), first->mOffset);
        }
        else
        {
            submitMultiDrawIndirect(idx_type, counts, offsets, idx_stride, batch_n,
                vb->getMegaBaseVertex(), vb->getMegaFirstIndex(), base_instance);
        }
    }

    struct RiggedBaseInstanceCache
    {
        const LLVOAvatar* lastAvatar = nullptr;
        U64 lastMeshId = 0;
        bool lastValid = false;
        U32 lastBaseInstance = 0u;

        inline bool resolve(LLVOAvatar* avatar, const LLMeshSkinInfo* skinInfo, const LLVertexBuffer* vb)
        {
            if (vb && LLVertexBuffer::isRiggedPreSkinActive())
            {
                if (vb->isPreSkinnedThisFrame(gFrameCount))
                {
                    lastBaseInstance = 0xFFFFFFFFu;
                    return true;
                }
                return false;
            }
            if (!avatar || !skinInfo)
            {
                return false;
            }
            if (avatar == lastAvatar && skinInfo->mHash == lastMeshId)
            {
                return lastValid;
            }
            const LLVOAvatar::MatrixPaletteCache& mpc = avatar->updateSkinInfoMatrixPalette(skinInfo);
            lastAvatar = avatar;
            lastMeshId = skinInfo->mHash;
            lastValid = (mpc.mJointCount > 0 && mpc.mUboOffset != 0xFFFFFFFFu);
            lastBaseInstance = lastValid ? LLVOAvatar::getBoneBaseInstance(mpc) : 0u;
            return lastValid;
        }
    };

    template <bool RequireVB, typename Collector>
    inline void collectRiggedMegaDraws(
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        RiggedBaseInstanceCache& cache,
        Collector& collector)
    {
        for (LLCullResult::drawinfo_iterator it = begin; it != end; )
        {
            LLDrawInfo* info = *it;
            LLCullResult::increment_iterator(it, end);
            if (!info || !info->mCount)
            {
                continue;
            }
            LLVertexBuffer* vb = info->mVertexBuffer.get();
            if constexpr (RequireVB)
            {
                if (!vb)
                {
                    continue;
                }
            }
            if (vb && vb->isRiggedMegaArena() && info->mModelMatrix == nullptr && collector.isEligible(info, vb))
            {
                if (cache.resolve(info->mAvatar, info->mSkinInfo, vb))
                {
                    if (vb->isMapped())
                    {
                        vb->unmapBuffer();
                    }
                    collector.emitMega(info, vb, cache.lastBaseInstance);
                }
                continue;
            }
            collector.emitFallback(info, vb);
        }
    }

    inline void pushCoalescedMegaCmd(
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand>& cmds,
        U32 count,
        U32 first_index,
        S32 base_vertex,
        U32 base_instance)
    {
        if (!cmds.empty())
        {
            auto& prev = cmds.back();
            if (prev.baseVertex == base_vertex
                && prev.baseInstance == base_instance
                && prev.firstIndex + prev.count == first_index)
            {
                prev.count += count;
                return;
            }
        }
        cmds.push_back({ count, 1u, first_index, base_vertex, base_instance });
    }

    inline U64 resolveBindlessTexHandle(LLTexture* tex)
    {
        if (!tex)
        {
            tex = LLViewerFetchedTexture::sWhiteImagep.get();
            if (!tex) return 0;
        }
        LLImageGL* gl_tex = tex->getGLTexture();
        if (!gl_tex || gl_tex->getTexName() == 0 || gl_tex->getTarget() != LLTexUnit::TT_TEXTURE)
        {
            return 0;
        }
        tex->setActive();
        return gl_tex->getBindlessHandle();
    }

    inline void pushCoalescedBindlessCmd(
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand>& cmds,
        std::vector<LLVertexBuffer::RiggedDrawData>& data,
        U32 count,
        U32 first_index,
        S32 base_vertex,
        U32 base_instance,
        U64 diffuse_h,
        F32 min_alpha = 0.f)
    {
        const U32 dlo = static_cast<U32>(diffuse_h & 0xFFFFFFFFull);
        const U32 dhi = static_cast<U32>(diffuse_h >> 32);
        if (!cmds.empty())
        {
            auto& prev_c = cmds.back();
            const auto& prev_d = data.back();
            if (prev_c.baseVertex == base_vertex
                && prev_c.baseInstance == base_instance
                && prev_c.firstIndex + prev_c.count == first_index
                && prev_d.diffuseLo == dlo
                && prev_d.diffuseHi == dhi
                && prev_d.params[0] == min_alpha)
            {
                prev_c.count += count;
                return;
            }
        }
        cmds.push_back({ count, 1u, first_index, base_vertex, base_instance });
        LLVertexBuffer::RiggedDrawData dd{};
        dd.diffuseLo = dlo;
        dd.diffuseHi = dhi;
        dd.params[0] = min_alpha;
        data.push_back(dd);
    }

    template <typename Bucket>
    inline Bucket& findOrCreateModelBucket(
        std::vector<Bucket>& buckets,
        size_t& active_buckets,
        const LLMatrix4* model_mat)
    {
        for (size_t b = 0; b < active_buckets; ++b)
        {
            if (buckets[b].modelMat == model_mat)
            {
                return buckets[b];
            }
        }
        if (active_buckets == buckets.size())
        {
            buckets.emplace_back();
        }
        Bucket& nb = buckets[active_buckets++];
        nb.clearForMatrix(model_mat);
        return nb;
    }

    struct StaticBindlessBucket
    {
        const LLMatrix4* modelMat = nullptr;
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand> cmds;
        std::vector<LLVertexBuffer::RiggedDrawData> data;

        void clearForMatrix(const LLMatrix4* m)
        {
            modelMat = m;
            cmds.clear();
            data.clear();
        }
    };

    // Shared static Mega-Arena bindless MDI path (used by pushBatches & pushMaskBatches).
    // Returns true if all draws were submitted (no fallback draws remain).
    template <bool UseAlphaMask>
    bool submitStaticBindlessMdiPass(
        LLDrawInfo**& begin,
        LLDrawInfo**& end,
        bool batch_textures,
        std::vector<LLDrawInfo*>& fallback_out)
    {
        if (!(gGLManager.mHasRiggedSSBO && glMultiDrawElementsIndirect
            && LLVertexBuffer::isStaticMegaArenaActive()
            && LLGLSLShader::sCurBoundShaderPtr
            && LLGLSLShader::sCurBoundShaderPtr->mHasRiggedBindless))
        {
            return false;
        }

        static std::vector<StaticBindlessBucket> sBuckets;
        size_t activeBuckets = 0;
        fallback_out.clear();

        for (LLCullResult::drawinfo_iterator it = begin; it != end; )
        {
            LLDrawInfo* info = *it;
            LLCullResult::increment_iterator(it, end);
            if (!info || !info->mCount)
            {
                continue;
            }
            LLVertexBuffer* vb = info->mVertexBuffer.get();
            if (vb && vb->isStaticMegaArena()
                && info->mTextureMatrix == nullptr
                && (!batch_textures || info->mTextureList.size() <= 1))
            {
                const U64 tex_h = resolveBindlessTexHandle(info->mTexture.get());
                if (tex_h != 0)
                {
                    if (vb->isMapped())
                    {
                        vb->unmapBuffer();
                    }
                    auto& bucket = findOrCreateModelBucket(sBuckets, activeBuckets, info->mModelMatrix);
                    const F32 cutoff = UseAlphaMask ? info->mAlphaMaskCutoff : 0.f;
                    pushCoalescedBindlessCmd(bucket.cmds, bucket.data,
                        info->mCount, vb->getMegaFirstIndex() + info->mOffset, vb->getMegaBaseVertex(), 0u, tex_h, cutoff);
                    continue;
                }
            }
            fallback_out.push_back(info);
        }

        if (activeBuckets > 0)
        {
            LLVertexBuffer::bindMegaArenaForDraw(LLGLSLShader::sCurBoundShaderPtr->mAttributeMask, LLVertexBuffer::MEGA_STATIC);
            for (size_t b = 0; b < activeBuckets; ++b)
            {
                const auto& bucket = sBuckets[b];
                if (bucket.cmds.empty()) continue;
                LLRenderPass::applyModelMatrix(bucket.modelMat);
                gGL.syncMatrices();
                LLVertexBuffer::submitBindlessMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
                    bucket.cmds.data(), bucket.data.data(), static_cast<U32>(bucket.cmds.size()));
            }
            LLVertexBuffer::resetBindlessDrawData();
        }

        if (fallback_out.empty())
        {
            return true;
        }
        begin = fallback_out.data();
        end = fallback_out.data() + fallback_out.size();
        return false;
    }

    template <bool CheckDoubleSided>
    struct UntexturedStaticDrawLess
    {
        bool operator()(const LLDrawInfo* a, const LLDrawInfo* b) const
        {
            if (a == b) return false;
            if (!a) return false;
            if (!b) return true;
            if constexpr (CheckDoubleSided)
            {
                const bool da = (a->mGLTFMaterial.notNull() && a->mGLTFMaterial->mDoubleSided);
                const bool db = (b->mGLTFMaterial.notNull() && b->mGLTFMaterial->mDoubleSided);
                if (da != db) return da < db;
            }
            else
            {
                if (a->mAvatar != b->mAvatar) return ptrLess(a->mAvatar.get(), b->mAvatar.get());
                if (a->mSkinInfo != b->mSkinInfo) return ptrLess(a->mSkinInfo.get(), b->mSkinInfo.get());
            }
            if (a->mVertexBuffer.get() != b->mVertexBuffer.get()) return ptrLess(a->mVertexBuffer.get(), b->mVertexBuffer.get());
            if (a->mModelMatrix != b->mModelMatrix) return ptrLess(a->mModelMatrix, b->mModelMatrix);
            return a->mOffset < b->mOffset;
        }
    };

    template <bool CheckDoubleSided>
    struct UntexturedStaticCanBatch
    {
        const LLVertexBuffer* vb;
        const LLMatrix4* modelMat;
        bool wantDisableCull;

        bool operator()(const LLDrawInfo* next) const
        {
            if constexpr (CheckDoubleSided)
            {
                const bool next_ds = (next->mGLTFMaterial.notNull() && next->mGLTFMaterial->mDoubleSided);
                if (next_ds != wantDisableCull)
                {
                    return false;
                }
            }
            return next->mVertexBuffer.get() == vb && next->mModelMatrix == modelMat;
        }
    };

    // Shared untextured static batch submission (used by pushUntexturedBatches & pushUntexturedGLTFBatches).
    template <bool CheckDoubleSided>
    void pushUntexturedStaticBatchesImpl(LLCullResult::drawinfo_iterator begin, LLCullResult::drawinfo_iterator end)
    {
        if (end - begin > 1)
        {
            std::sort(begin, end, UntexturedStaticDrawLess<CheckDoubleSided>{});
        }

        ScopedCullFaceState cull_guard(CheckDoubleSided);
        BatchDrawState state;

        for (LLCullResult::drawinfo_iterator i = begin; i != end; )
        {
#if defined(_MSC_VER)
            if (i + 2 < end)
            {
                LLDrawInfo* pf = *(i + 2);
                _mm_prefetch(reinterpret_cast<const char*>(pf), _MM_HINT_T0);
                if (pf)
                {
                    _mm_prefetch(reinterpret_cast<const char*>(pf->mVertexBuffer.get()), _MM_HINT_T0);
                }
            }
#endif
            LLDrawInfo* first = *i;
            LLCullResult::increment_iterator(i, end);
            if (!first || !first->mCount || !first->mVertexBuffer)
            {
                continue;
            }

            bool want_disable_cull = false;
            if constexpr (CheckDoubleSided)
            {
                want_disable_cull = (first->mGLTFMaterial.notNull() && first->mGLTFMaterial->mDoubleSided);
                cull_guard.setDoubleSided(want_disable_cull);
            }

            LLVertexBuffer* vb = first->mVertexBuffer.get();
            const LLMatrix4* model_mat = first->mModelMatrix;
            state.syncMatrixAndBuffer(model_mat, vb);

            emitCoalescedDrawBatch(i, end, first, vb, state.idxStride, state.idxType, 0u,
                UntexturedStaticCanBatch<CheckDoubleSided>{ vb, model_mat, want_disable_cull });
        }
    }

    template <bool UseAlphaMask>
    struct BindlessRiggedMegaCollector
    {
        bool batchTextures;
        U64 resolvedTexHandle = 0;
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand>& cmds;
        std::vector<LLVertexBuffer::RiggedDrawData>& data;
        std::vector<LLDrawInfo*>& fallback;

        bool isEligible(const LLDrawInfo* info, const LLVertexBuffer*)
        {
            if (info->mTextureMatrix != nullptr || (batchTextures && info->mTextureList.size() > 1))
            {
                return false;
            }
            resolvedTexHandle = resolveBindlessTexHandle(info->mTexture.get());
            return resolvedTexHandle != 0;
        }

        void emitMega(const LLDrawInfo* info, const LLVertexBuffer* vb, U32 base_instance)
        {
            const F32 cutoff = UseAlphaMask ? info->mAlphaMaskCutoff : 0.f;
            pushCoalescedBindlessCmd(cmds, data,
                info->mCount, vb->getMegaFirstIndex() + info->mOffset, vb->getMegaBaseVertex(),
                base_instance, resolvedTexHandle, cutoff);
        }

        void emitFallback(LLDrawInfo* info, LLVertexBuffer*)
        {
            fallback.push_back(info);
        }
    };

    template <bool UseAlphaMask>
    void collectAndSubmitRiggedBindlessMega(
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        bool batch_textures,
        std::vector<LLDrawInfo*>& fallback_out)
    {
        static std::vector<LLVertexBuffer::DrawElementsIndirectCommand> sBindlessCmds;
        static std::vector<LLVertexBuffer::RiggedDrawData> sBindlessData;
        sBindlessCmds.clear();
        sBindlessData.clear();

        RiggedBaseInstanceCache cache;
        BindlessRiggedMegaCollector<UseAlphaMask> collector{ batch_textures, 0, sBindlessCmds, sBindlessData, fallback_out };
        collectRiggedMegaDraws<false>(begin, end, cache, collector);

        if (!sBindlessCmds.empty())
        {
            LLVOAvatar::bindBoneSSBO();
            LLVertexBuffer::bindMegaArenaForDraw(LLGLSLShader::sCurBoundShaderPtr->mAttributeMask);
            LLRenderPass::applyModelMatrix(static_cast<const LLMatrix4*>(nullptr));
            gGL.syncMatrices();
            LLVertexBuffer::submitBindlessMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
                sBindlessCmds.data(), sBindlessData.data(), static_cast<U32>(sBindlessCmds.size()));
            LLVertexBuffer::resetBindlessDrawData();
        }
    }

    struct MegaRiggedDraw
    {
        F32 cutoff;
        LLViewerTexture* tex;
        S32 baseVertex;
        U32 firstIndex;
        U32 count;
        U32 baseInstance;
    };

    template <bool UseAlphaMask>
    struct MegaRiggedDrawLess
    {
        bool operator()(const MegaRiggedDraw& a, const MegaRiggedDraw& b) const
        {
            if constexpr (UseAlphaMask)
            {
                if (a.cutoff != b.cutoff) return a.cutoff < b.cutoff;
            }
            if (a.tex != b.tex) return ptrLess(a.tex, b.tex);
            if (a.baseVertex != b.baseVertex) return a.baseVertex < b.baseVertex;
            return a.firstIndex < b.firstIndex;
        }
    };

    template <bool UseAlphaMask>
    struct SortedRiggedMegaCollector
    {
        bool batchTextures;
        std::vector<MegaRiggedDraw>& draws;
        std::vector<LLDrawInfo*>& fallback;

        bool isEligible(const LLDrawInfo* info, const LLVertexBuffer*) const
        {
            return info->mTextureMatrix == nullptr && (!batchTextures || info->mTextureList.size() <= 1);
        }

        void emitMega(const LLDrawInfo* info, const LLVertexBuffer* vb, U32 base_instance)
        {
            draws.push_back({
                UseAlphaMask ? info->mAlphaMaskCutoff : 0.f,
                info->mTexture.get(),
                vb->getMegaBaseVertex(),
                vb->getMegaFirstIndex() + info->mOffset,
                info->mCount,
                base_instance
            });
        }

        void emitFallback(LLDrawInfo* info, LLVertexBuffer*)
        {
            fallback.push_back(info);
        }
    };

    template <bool UseAlphaMask>
    void collectAndSubmitRiggedSortedMega(
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        bool batch_textures,
        F32& last_cutoff,
        std::vector<LLDrawInfo*>& fallback_out)
    {
        static std::vector<MegaRiggedDraw> sMegaDraws;
        static std::vector<LLVertexBuffer::DrawElementsIndirectCommand> sMegaCmds;
        sMegaDraws.clear();

        RiggedBaseInstanceCache cache;
        SortedRiggedMegaCollector<UseAlphaMask> collector{ batch_textures, sMegaDraws, fallback_out };
        collectRiggedMegaDraws<false>(begin, end, cache, collector);

        if (sMegaDraws.empty())
        {
            return;
        }
        if (sMegaDraws.size() > 1)
        {
            std::sort(sMegaDraws.begin(), sMegaDraws.end(), MegaRiggedDrawLess<UseAlphaMask>{});
        }

        LLVOAvatar::bindBoneSSBO();
        LLVertexBuffer::bindMegaArenaForDraw(LLGLSLShader::sCurBoundShaderPtr->mAttributeMask);
        LLRenderPass::applyModelMatrix(static_cast<const LLMatrix4*>(nullptr));
        gGL.syncMatrices();

        BatchDrawState tex_state;
        const size_t n_mega = sMegaDraws.size();
        for (size_t idx = 0; idx < n_mega; )
        {
            const F32 cur_cutoff = sMegaDraws[idx].cutoff;
            LLViewerTexture* cur_tex = sMegaDraws[idx].tex;
            if constexpr (UseAlphaMask)
            {
                if (cur_cutoff != last_cutoff)
                {
                    LLGLSLShader::sCurBoundShaderPtr->setMinimumAlpha(cur_cutoff);
                    last_cutoff = cur_cutoff;
                }
            }
            tex_state.syncTexture0(cur_tex);

            sMegaCmds.clear();
            while (idx < n_mega && sMegaDraws[idx].tex == cur_tex
                && (!UseAlphaMask || sMegaDraws[idx].cutoff == cur_cutoff))
            {
                const MegaRiggedDraw& d = sMegaDraws[idx++];
                pushCoalescedMegaCmd(sMegaCmds, d.count, d.firstIndex, d.baseVertex, d.baseInstance);
            }
            LLVertexBuffer::submitMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT, sMegaCmds.data(), static_cast<U32>(sMegaCmds.size()));
        }
    }

    struct RiggedMaskFallbackLess
    {
        bool operator()(const LLDrawInfo* a, const LLDrawInfo* b) const
        {
            if (a == b) return false;
            if (!a) return false;
            if (!b) return true;
            if (a->mAvatar != b->mAvatar) return ptrLess(a->mAvatar.get(), b->mAvatar.get());
            if (a->mSkinInfo != b->mSkinInfo) return ptrLess(a->mSkinInfo.get(), b->mSkinInfo.get());
            if (a->mAlphaMaskCutoff != b->mAlphaMaskCutoff) return a->mAlphaMaskCutoff < b->mAlphaMaskCutoff;
            if (a->mTexture.get() != b->mTexture.get()) return ptrLess(a->mTexture.get(), b->mTexture.get());
            if (a->mVertexBuffer.get() != b->mVertexBuffer.get()) return ptrLess(a->mVertexBuffer.get(), b->mVertexBuffer.get());
            if (a->mModelMatrix != b->mModelMatrix) return ptrLess(a->mModelMatrix, b->mModelMatrix);
            return a->mOffset < b->mOffset;
        }
    };

    template <bool UseAlphaMask>
    struct RiggedTexturedCanBatch
    {
        const LLDrawInfo* first;
        const LLVertexBuffer* vb;
        const LLViewerTexture* tex;
        F32 lastCutoff;
        bool batchTextures;

        bool operator()(const LLDrawInfo* next) const
        {
            if constexpr (UseAlphaMask)
            {
                if (next->mAlphaMaskCutoff != lastCutoff)
                {
                    return false;
                }
            }
            return next->mAvatar == first->mAvatar
                && next->mSkinInfo == first->mSkinInfo
                && next->mVertexBuffer.get() == vb
                && next->mModelMatrix == first->mModelMatrix
                && next->mTexture.get() == tex
                && next->mTextureMatrix == nullptr
                && (!batchTextures || next->mTextureList.size() <= 1);
        }
    };

    template <bool UseAlphaMask>
    void drawRiggedTexturedFallback(
        LLRenderPass* self,
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        bool texture,
        bool batch_textures,
        F32 last_cutoff)
    {
        if (begin == end)
        {
            return;
        }

        ScopedDisableRiggedPreSkin preskin_guard;
        if constexpr (UseAlphaMask)
        {
            if (end - begin > 1)
            {
                std::sort(begin, end, RiggedMaskFallbackLess{});
            }
        }

        const LLVOAvatar* lastAvatar = nullptr;
        U64 lastMeshId = 0;
        bool skipLastSkin = false;
        BatchDrawState state;

        for (LLCullResult::drawinfo_iterator i = begin; i != end; )
        {
#if defined(_MSC_VER)
            if (i + 2 < end)
            {
                LLDrawInfo* pf = *(i + 2);
                _mm_prefetch(reinterpret_cast<const char*>(pf), _MM_HINT_T0);
                if (pf && pf->mTexture.notNull())
                {
                    _mm_prefetch(reinterpret_cast<const char*>(pf->mTexture.get()), _MM_HINT_T0);
                }
            }
#endif
            LLDrawInfo* first = *i;
            LLCullResult::increment_iterator(i, end);

            if (!first || !first->mCount)
            {
                continue;
            }
            if (!LLRenderPass::uploadMatrixPalette(first->mAvatar, first->mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
            {
                continue;
            }
            if constexpr (UseAlphaMask)
            {
                if (first->mAlphaMaskCutoff != last_cutoff)
                {
                    LLGLSLShader::sCurBoundShaderPtr->setMinimumAlpha(first->mAlphaMaskCutoff);
                    last_cutoff = first->mAlphaMaskCutoff;
                }
            }
            if ((batch_textures && first->mTextureList.size() > 1) || first->mTextureMatrix != nullptr || !first->mVertexBuffer)
            {
                self->pushBatch(*first, texture, batch_textures);
                state.invalidateAll();
                continue;
            }

            LLViewerTexture* tex = first->mTexture.get();
            LLVertexBuffer* vb = first->mVertexBuffer.get();
            state.syncMatrixTexAndBuffer(first->mModelMatrix, tex, vb);

            const U32 base_inst = gGLManager.mHasRiggedSSBO ? LLVertexBuffer::sCurrentBoneBaseInstance : 0u;
            emitCoalescedDrawBatch(i, end, first, vb, state.idxStride, state.idxType, base_inst,
                RiggedTexturedCanBatch<UseAlphaMask>{ first, vb, tex, last_cutoff, batch_textures });
        }
    }

    // Shared rigged textured/alpha-mask submission path (used by pushRiggedBatches & pushRiggedMaskBatches).
    template <bool UseAlphaMask>
    void pushRiggedTexturedBatchesImpl(LLRenderPass* self, U32 type, bool texture, bool batch_textures)
    {
        auto* begin = gPipeline.beginRenderMap(type);
        auto* end = gPipeline.endRenderMap(type);
        F32 last_cutoff = -1.f;

        if (gGLManager.mHasRiggedSSBO && glMultiDrawElementsIndirect && LLVertexBuffer::isMegaArenaActive())
        {
            static std::vector<LLDrawInfo*> sFallbackDraws;
            sFallbackDraws.clear();

            const bool use_bindless = LLGLSLShader::sCurBoundShaderPtr && LLGLSLShader::sCurBoundShaderPtr->mHasRiggedBindless;
            if (use_bindless)
            {
                collectAndSubmitRiggedBindlessMega<UseAlphaMask>(begin, end, batch_textures, sFallbackDraws);
            }
            else
            {
                collectAndSubmitRiggedSortedMega<UseAlphaMask>(begin, end, batch_textures, last_cutoff, sFallbackDraws);
            }

            if (sFallbackDraws.empty())
            {
                return;
            }
            begin = sFallbackDraws.data();
            end = sFallbackDraws.data() + sFallbackDraws.size();
        }

        drawRiggedTexturedFallback<UseAlphaMask>(self, begin, end, texture, batch_textures, last_cutoff);
    }

    struct StaticBatchSortKey
    {
        F32 cutoff;
        U32 offset;
        LLViewerTexture* tex;
        LLVertexBuffer* vb;
        const LLMatrix4* mat;
        LLDrawInfo* info;
    };

    template <bool UseAlphaMask>
    struct StaticBatchSortKeyLess
    {
        bool operator()(const StaticBatchSortKey& a, const StaticBatchSortKey& b) const
        {
            if constexpr (UseAlphaMask)
            {
                if (a.cutoff != b.cutoff) return a.cutoff < b.cutoff;
            }
            if (a.tex != b.tex) return ptrLess(a.tex, b.tex);
            if (a.vb != b.vb) return ptrLess(a.vb, b.vb);
            if (a.mat != b.mat) return ptrLess(a.mat, b.mat);
            return a.offset < b.offset;
        }
    };

    template <bool UseAlphaMask>
    struct StaticTexturedCanBatch
    {
        const StaticBatchSortKey& firstKey;
        bool batchTextures;

        bool operator()(const StaticBatchSortKey& kn) const
        {
            if constexpr (UseAlphaMask)
            {
                if (kn.cutoff != firstKey.cutoff)
                {
                    return false;
                }
            }
            if (kn.tex != firstKey.tex || kn.vb != firstKey.vb || kn.mat != firstKey.mat)
            {
                return false;
            }
            const LLDrawInfo* next = kn.info;
            return next->mTextureMatrix == nullptr && (!batchTextures || next->mTextureList.size() <= 1);
        }
    };

    // Shared static textured/alpha-mask submission path (used by pushBatches & pushMaskBatches).
    template <bool UseAlphaMask>
    void pushTexturedStaticBatchesImpl(LLRenderPass* self, U32 type, bool texture, bool batch_textures)
    {
        auto* begin = gPipeline.beginRenderMap(type);
        auto* end = gPipeline.endRenderMap(type);

        static std::vector<LLDrawInfo*> sStaticFallbackDraws;
        if (texture && submitStaticBindlessMdiPass<UseAlphaMask>(begin, end, batch_textures, sStaticFallbackDraws))
        {
            return;
        }

        static std::vector<StaticBatchSortKey> sKeys;
        sKeys.clear();
        for (LLCullResult::drawinfo_iterator it = begin; it != end; )
        {
#if defined(_MSC_VER)
            if (it + 2 < end)
            {
                _mm_prefetch(reinterpret_cast<const char*>(*(it + 2)), _MM_HINT_T0);
            }
#endif
            LLDrawInfo* info = *it;
            LLCullResult::increment_iterator(it, end);
            if (info && info->mCount)
            {
                sKeys.push_back({
                    UseAlphaMask ? info->mAlphaMaskCutoff : 0.f,
                    info->mOffset,
                    info->mTexture.get(),
                    info->mVertexBuffer.get(),
                    info->mModelMatrix,
                    info
                });
            }
        }
        if (sKeys.empty())
        {
            return;
        }
        if (sKeys.size() > 1)
        {
            std::sort(sKeys.begin(), sKeys.end(), StaticBatchSortKeyLess<UseAlphaMask>{});
        }

        [[maybe_unused]] F32 last_cutoff = -1.f;
        BatchDrawState state;
        const StaticBatchSortKey* cur = sKeys.data();
        const StaticBatchSortKey* const keys_end = cur + sKeys.size();
        while (cur != keys_end)
        {
#if defined(_MSC_VER)
            if (cur + 2 < keys_end)
            {
                const StaticBatchSortKey& pf = *(cur + 2);
                _mm_prefetch(reinterpret_cast<const char*>(pf.info), _MM_HINT_T0);
                if (pf.tex)
                {
                    _mm_prefetch(reinterpret_cast<const char*>(pf.tex), _MM_HINT_T0);
                }
            }
#endif
            const StaticBatchSortKey& k0 = *cur++;
            LLDrawInfo* first = k0.info;
            if constexpr (UseAlphaMask)
            {
                if (k0.cutoff != last_cutoff)
                {
                    LLGLSLShader::sCurBoundShaderPtr->setMinimumAlpha(k0.cutoff);
                    last_cutoff = k0.cutoff;
                }
            }
            if ((batch_textures && first->mTextureList.size() > 1) || first->mTextureMatrix != nullptr || !k0.vb)
            {
                self->pushBatch(*first, texture, batch_textures);
                state.invalidateAll();
                continue;
            }

            state.syncMatrixTexAndBuffer(k0.mat, k0.tex, k0.vb);
            emitCoalescedDrawBatch(cur, keys_end, first, k0.vb, state.idxStride, state.idxType, 0u,
                StaticTexturedCanBatch<UseAlphaMask>{ k0, batch_textures });
        }
    }

    struct UntexKey
    {
        LLVertexBuffer* vb;
        const LLMatrix4* mat;
        U32 offset;
        LLDrawInfo* info;
    };

    struct UntexKeyLess
    {
        bool operator()(const UntexKey& a, const UntexKey& b) const
        {
            if (a.vb != b.vb) return ptrLess(a.vb, b.vb);
            if (a.mat != b.mat) return ptrLess(a.mat, b.mat);
            return a.offset < b.offset;
        }
    };

    struct UntexKeyCanBatch
    {
        const UntexKey& firstKey;

        bool operator()(const UntexKey& kn) const
        {
            return kn.vb == firstKey.vb && kn.mat == firstKey.mat;
        }
    };

    struct StaticUntexBucket
    {
        const LLMatrix4* modelMat = nullptr;
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand> cmds;

        void clearForMatrix(const LLMatrix4* m)
        {
            modelMat = m;
            cmds.clear();
        }
    };

    void submitStaticUntexMegaBuckets(const U32* types, size_t num_types, std::vector<UntexKey>& fallback_keys)
    {
        const bool use_static_mega = gGLManager.mHasRiggedSSBO && glMultiDrawElementsIndirect && LLVertexBuffer::isStaticMegaArenaActive();
        static std::vector<StaticUntexBucket> sStaticMegaBuckets;
        size_t activeBuckets = 0;

        for (size_t t = 0; t < num_types; ++t)
        {
            auto* begin = gPipeline.beginRenderMap(types[t]);
            auto* end = gPipeline.endRenderMap(types[t]);
            for (LLCullResult::drawinfo_iterator i = begin; i != end; )
            {
#if defined(_MSC_VER)
                if (i + 2 < end)
                {
                    _mm_prefetch(reinterpret_cast<const char*>(*(i + 2)), _MM_HINT_T0);
                }
#endif
                LLDrawInfo* info = *i;
                LLCullResult::increment_iterator(i, end);
                if (!info || !info->mCount || !info->mVertexBuffer)
                {
                    continue;
                }
                LLVertexBuffer* vb = info->mVertexBuffer.get();
                if (use_static_mega && vb->isStaticMegaArena())
                {
                    if (vb->isMapped())
                    {
                        vb->unmapBuffer();
                    }
                    auto& bucket = findOrCreateModelBucket(sStaticMegaBuckets, activeBuckets, info->mModelMatrix);
                    pushCoalescedMegaCmd(bucket.cmds, info->mCount, vb->getMegaFirstIndex() + info->mOffset, vb->getMegaBaseVertex(), 0u);
                    continue;
                }
                fallback_keys.push_back({ vb, info->mModelMatrix, info->mOffset, info });
            }
        }

        if (activeBuckets > 0)
        {
            LLVertexBuffer::bindMegaArenaForDraw(LLGLSLShader::sCurBoundShaderPtr->mAttributeMask, LLVertexBuffer::MEGA_STATIC);
            for (size_t b = 0; b < activeBuckets; ++b)
            {
                const auto& bucket = sStaticMegaBuckets[b];
                if (bucket.cmds.empty()) continue;
                LLRenderPass::applyModelMatrix(bucket.modelMat);
                gGL.syncMatrices();
                LLVertexBuffer::submitMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
                    bucket.cmds.data(), static_cast<U32>(bucket.cmds.size()));
            }
        }
    }

    void pushUntexturedStaticBatchesMulti(const U32* types, size_t num_types)
    {
        static std::vector<UntexKey> sStaticKeys;
        sStaticKeys.clear();
        submitStaticUntexMegaBuckets(types, num_types, sStaticKeys);

        if (sStaticKeys.empty())
        {
            return;
        }
        if (sStaticKeys.size() > 1)
        {
            std::sort(sStaticKeys.begin(), sStaticKeys.end(), UntexKeyLess{});
        }

        BatchDrawState state;
        const UntexKey* cur = sStaticKeys.data();
        const UntexKey* const keys_end = cur + sStaticKeys.size();
        while (cur != keys_end)
        {
#if defined(_MSC_VER)
            if (cur + 2 < keys_end)
            {
                _mm_prefetch(reinterpret_cast<const char*>((cur + 2)->info), _MM_HINT_T0);
            }
#endif
            const UntexKey& k0 = *cur++;
            state.syncMatrixAndBuffer(k0.mat, k0.vb);
            emitCoalescedDrawBatch(cur, keys_end, k0.info, k0.vb, state.idxStride, state.idxType, 0u, UntexKeyCanBatch{ k0 });
        }
    }

    struct RiggedKey
    {
        LLVOAvatar* avatar;
        const LLMeshSkinInfo* skin;
        LLVertexBuffer* vb;
        const LLMatrix4* mat;
        U32 offset;
        LLDrawInfo* info;
    };

    struct RiggedKeyLess
    {
        bool operator()(const RiggedKey& a, const RiggedKey& b) const
        {
            if (a.avatar != b.avatar) return ptrLess(a.avatar, b.avatar);
            if (a.skin != b.skin) return ptrLess(a.skin, b.skin);
            if (a.vb != b.vb) return ptrLess(a.vb, b.vb);
            if (a.mat != b.mat) return ptrLess(a.mat, b.mat);
            return a.offset < b.offset;
        }
    };

    struct RiggedKeyCanBatch
    {
        const RiggedKey& firstKey;

        bool operator()(const RiggedKey& kn) const
        {
            return kn.vb == firstKey.vb
                && kn.mat == firstKey.mat
                && kn.avatar == firstKey.avatar
                && kn.skin == firstKey.skin;
        }
    };

    struct UntexRiggedMegaCollector
    {
        bool useMegaSsbo;
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand>& cmds;
        std::vector<RiggedKey>& fallbackKeys;

        bool isEligible(const LLDrawInfo*, const LLVertexBuffer*) const
        {
            return useMegaSsbo;
        }

        void emitMega(const LLDrawInfo* info, const LLVertexBuffer* vb, U32 base_instance)
        {
            pushCoalescedMegaCmd(cmds, info->mCount, vb->getMegaFirstIndex() + info->mOffset, vb->getMegaBaseVertex(), base_instance);
        }

        void emitFallback(LLDrawInfo* info, LLVertexBuffer* vb)
        {
            fallbackKeys.push_back({ info->mAvatar.get(), info->mSkinInfo.get(), vb, info->mModelMatrix, info->mOffset, info });
        }
    };

    void submitRiggedUntexMegaCmds(const U32* types, size_t num_types, std::vector<RiggedKey>& fallback_keys)
    {
        const bool use_mega_ssbo = gGLManager.mHasRiggedSSBO && glMultiDrawElementsIndirect && LLVertexBuffer::isMegaArenaActive();
        static std::vector<LLVertexBuffer::DrawElementsIndirectCommand> sMegaCmds;
        sMegaCmds.clear();

        RiggedBaseInstanceCache cache;
        UntexRiggedMegaCollector collector{ use_mega_ssbo, sMegaCmds, fallback_keys };
        for (size_t t = 0; t < num_types; ++t)
        {
            const U32 pass_type = types[t] + 1;
            collectRiggedMegaDraws<true>(gPipeline.beginRenderMap(pass_type), gPipeline.endRenderMap(pass_type), cache, collector);
        }

        if (!sMegaCmds.empty())
        {
            LLVOAvatar::bindBoneSSBO();
            LLVertexBuffer::bindMegaArenaForDraw(LLGLSLShader::sCurBoundShaderPtr->mAttributeMask);
            LLRenderPass::applyModelMatrix(static_cast<const LLMatrix4*>(nullptr));
            gGL.syncMatrices();
            LLVertexBuffer::submitMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
                sMegaCmds.data(), static_cast<U32>(sMegaCmds.size()));
        }
    }

    void pushUntexturedRiggedBatchesMulti(const U32* types, size_t num_types)
    {
        static std::vector<RiggedKey> sRiggedKeys;
        sRiggedKeys.clear();
        submitRiggedUntexMegaCmds(types, num_types, sRiggedKeys);

        if (sRiggedKeys.empty())
        {
            return;
        }

        ScopedDisableRiggedPreSkin preskin_guard;
        if (sRiggedKeys.size() > 1)
        {
            std::sort(sRiggedKeys.begin(), sRiggedKeys.end(), RiggedKeyLess{});
        }

        BatchDrawState state;
        const LLVOAvatar* lastAvatar = nullptr;
        U64 lastMeshId = 0;
        bool skipLastSkin = false;

        const RiggedKey* cur = sRiggedKeys.data();
        const RiggedKey* const keys_end = cur + sRiggedKeys.size();
        while (cur != keys_end)
        {
#if defined(_MSC_VER)
            if (cur + 2 < keys_end)
            {
                _mm_prefetch(reinterpret_cast<const char*>((cur + 2)->info), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>((cur + 2)->vb), _MM_HINT_T0);
            }
#endif
            const RiggedKey& k0 = *cur++;
            if (!LLRenderPass::uploadMatrixPalette(k0.avatar, k0.skin, lastAvatar, lastMeshId, skipLastSkin))
            {
                continue;
            }
            state.syncMatrixAndBuffer(k0.mat, k0.vb);
            const U32 base_inst = gGLManager.mHasRiggedSSBO ? LLVertexBuffer::sCurrentBoneBaseInstance : 0u;
            emitCoalescedDrawBatch(cur, keys_end, k0.info, k0.vb, state.idxStride, state.idxType, base_inst, RiggedKeyCanBatch{ k0 });
        }
    }

    struct MegaGLTFDraw
    {
        U8 doubleSided;
        LLFetchedGLTFMaterial* mat;
        LLViewerTexture* tex;
        S32 baseVertex;
        U32 firstIndex;
        U32 count;
        U32 baseInstance;
    };

    struct MegaGLTFDrawLess
    {
        bool operator()(const MegaGLTFDraw& a, const MegaGLTFDraw& b) const
        {
            if (a.doubleSided != b.doubleSided) return a.doubleSided < b.doubleSided;
            if (a.mat != b.mat) return ptrLess(a.mat, b.mat);
            if (a.tex != b.tex) return ptrLess(a.tex, b.tex);
            if (a.baseVertex != b.baseVertex) return a.baseVertex < b.baseVertex;
            return a.firstIndex < b.firstIndex;
        }
    };

    struct RiggedGltfMegaCollector
    {
        std::vector<MegaGLTFDraw>& draws;
        std::vector<LLDrawInfo*>& fallback;

        bool isEligible(const LLDrawInfo* info, const LLVertexBuffer*) const
        {
            return info->mTextureMatrix == nullptr;
        }

        void emitMega(const LLDrawInfo* info, const LLVertexBuffer* vb, U32 base_instance)
        {
            LLFetchedGLTFMaterial* mat_ptr = info->mGLTFMaterial.get();
            draws.push_back({
                (mat_ptr && mat_ptr->mDoubleSided) ? U8(1) : U8(0),
                mat_ptr,
                info->mTexture.get(),
                vb->getMegaBaseVertex(),
                vb->getMegaFirstIndex() + info->mOffset,
                info->mCount,
                base_instance
            });
        }

        void emitFallback(LLDrawInfo* info, LLVertexBuffer*)
        {
            fallback.push_back(info);
        }
    };

    void submitRiggedGLTFMegaDraws(
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        std::vector<LLDrawInfo*>& fallback_out,
        ScopedCullFaceState& cull_guard)
    {
        static std::vector<MegaGLTFDraw> sMegaGltf;
        static std::vector<LLVertexBuffer::DrawElementsIndirectCommand> sMegaCmds;
        sMegaGltf.clear();

        RiggedBaseInstanceCache cache;
        RiggedGltfMegaCollector collector{ sMegaGltf, fallback_out };
        collectRiggedMegaDraws<false>(begin, end, cache, collector);

        if (sMegaGltf.empty())
        {
            return;
        }
        if (sMegaGltf.size() > 1)
        {
            std::sort(sMegaGltf.begin(), sMegaGltf.end(), MegaGLTFDrawLess{});
        }

        LLVOAvatar::bindBoneSSBO();
        LLVertexBuffer::bindMegaArenaForDraw(LLGLSLShader::sCurBoundShaderPtr->mAttributeMask);
        LLRenderPass::applyModelMatrix(static_cast<const LLMatrix4*>(nullptr));
        gGL.syncMatrices();

        const size_t n_mega = sMegaGltf.size();
        for (size_t idx = 0; idx < n_mega; )
        {
            const U8 cur_ds = sMegaGltf[idx].doubleSided;
            LLFetchedGLTFMaterial* cur_mat = sMegaGltf[idx].mat;
            LLViewerTexture* cur_tex = sMegaGltf[idx].tex;
            cull_guard.setDoubleSided(cur_ds != 0);
            if (cur_mat)
            {
                cur_mat->bind(cur_tex);
            }
            sMegaCmds.clear();
            while (idx < n_mega
                && sMegaGltf[idx].doubleSided == cur_ds
                && sMegaGltf[idx].mat == cur_mat
                && sMegaGltf[idx].tex == cur_tex)
            {
                const MegaGLTFDraw& d = sMegaGltf[idx++];
                pushCoalescedMegaCmd(sMegaCmds, d.count, d.firstIndex, d.baseVertex, d.baseInstance);
            }
            LLVertexBuffer::submitMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
                sMegaCmds.data(), static_cast<U32>(sMegaCmds.size()));
        }
    }

    struct RiggedGltfFallbackLess
    {
        bool operator()(const LLDrawInfo* a, const LLDrawInfo* b) const
        {
            if (a == b) return false;
            if (!a) return false;
            if (!b) return true;
            if (a->mAvatar != b->mAvatar) return ptrLess(a->mAvatar.get(), b->mAvatar.get());
            if (a->mSkinInfo != b->mSkinInfo) return ptrLess(a->mSkinInfo.get(), b->mSkinInfo.get());
            if (a->mGLTFMaterial.get() != b->mGLTFMaterial.get()) return ptrLess(a->mGLTFMaterial.get(), b->mGLTFMaterial.get());
            if (a->mTexture.get() != b->mTexture.get()) return ptrLess(a->mTexture.get(), b->mTexture.get());
            if (a->mVertexBuffer.get() != b->mVertexBuffer.get()) return ptrLess(a->mVertexBuffer.get(), b->mVertexBuffer.get());
            if (a->mModelMatrix != b->mModelMatrix) return ptrLess(a->mModelMatrix, b->mModelMatrix);
            return a->mOffset < b->mOffset;
        }
    };

    template <bool Rigged>
    struct GltfCanBatch
    {
        const LLDrawInfo* first;
        const LLFetchedGLTFMaterial* matPtr;
        const LLViewerTexture* texPtr;
        const LLVertexBuffer* vb;

        bool operator()(const LLDrawInfo* next) const
        {
            if constexpr (Rigged)
            {
                if (next->mAvatar != first->mAvatar || next->mSkinInfo != first->mSkinInfo)
                {
                    return false;
                }
            }
            return next->mGLTFMaterial.get() == matPtr
                && next->mTexture.get() == texPtr
                && next->mVertexBuffer.get() == vb
                && next->mModelMatrix == first->mModelMatrix
                && next->mTextureMatrix == nullptr;
        }
    };

    struct RiggedSkinCache
    {
        const LLVOAvatar* lastAvatar = nullptr;
        U64 lastMeshId = 0;
        bool skipLastSkin = false;
    };

    template <bool Rigged>
    void pushGLTFBatchesLoop(
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        ScopedCullFaceState& cull_guard)
    {
        if (begin == end)
        {
            return;
        }

        ScopedDisableRiggedPreSkin preskin_guard(Rigged);
        if constexpr (Rigged)
        {
            if (end - begin > 1)
            {
                std::sort(begin, end, RiggedGltfFallbackLess{});
            }
        }

        [[maybe_unused]] RiggedSkinCache skin_cache;
        const LLFetchedGLTFMaterial* last_mat = nullptr;
        const LLViewerTexture* last_tex = nullptr;
        BatchDrawState state;

        for (LLCullResult::drawinfo_iterator i = begin; i != end; )
        {
#if defined(_MSC_VER)
            if (i + 2 < end)
            {
                LLDrawInfo* pf = *(i + 2);
                _mm_prefetch(reinterpret_cast<const char*>(pf), _MM_HINT_T0);
                if (pf)
                {
                    _mm_prefetch(reinterpret_cast<const char*>(pf->mVertexBuffer.get()), _MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char*>(pf->mTexture.get()), _MM_HINT_T0);
                }
            }
#endif
            LL_PROFILE_ZONE_NAMED_CATEGORY_DRAWPOOL(Rigged ? "pushRiggedGLTFBatch" : "pushGLTFBatch");
            LLDrawInfo* first = *i;
            LLCullResult::increment_iterator(i, end);
            if (!first || !first->mCount || !first->mVertexBuffer)
            {
                continue;
            }
            if constexpr (Rigged)
            {
                if (!LLRenderPass::uploadMatrixPalette(first->mAvatar, first->mSkinInfo,
                        skin_cache.lastAvatar, skin_cache.lastMeshId, skin_cache.skipLastSkin))
                {
                    continue;
                }
            }

            auto& mat = first->mGLTFMaterial;
            const LLFetchedGLTFMaterial* mat_ptr = mat.get();
            const LLViewerTexture* tex_ptr = first->mTexture.get();
            if (mat_ptr && (mat_ptr != last_mat || tex_ptr != last_tex))
            {
                mat->bind(first->mTexture);
                last_mat = mat_ptr;
                last_tex = tex_ptr;
            }

            cull_guard.setDoubleSided(mat_ptr && mat_ptr->mDoubleSided);

            LLVertexBuffer* vb = first->mVertexBuffer.get();
            if (!first->mTextureMatrix)
            {
                state.syncMatrixAndBuffer(first->mModelMatrix, vb);
                const U32 base_inst = (Rigged && gGLManager.mHasRiggedSSBO) ? LLVertexBuffer::sCurrentBoneBaseInstance : 0u;
                emitCoalescedDrawBatch(i, end, first, vb, state.idxStride, state.idxType, base_inst,
                    GltfCanBatch<Rigged>{ first, mat_ptr, tex_ptr, vb });
            }
            else
            {
                setupTextureMatrix(*first);
                LLRenderPass::applyModelMatrix(*first);
                state.syncBuffer(vb);
                vb->drawRange(LLRender::TRIANGLES, first->mStart, first->mEnd, first->mCount, first->mOffset);
                teardownTextureMatrix(*first);
                state.invalidateMatrices();
            }
        }
    }

    struct UntexRiggedGltfMegaCollector
    {
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand>& singleCmds;
        std::vector<LLVertexBuffer::DrawElementsIndirectCommand>& doubleCmds;
        std::vector<LLDrawInfo*>& fallback;

        bool isEligible(const LLDrawInfo*, const LLVertexBuffer*) const
        {
            return true;
        }

        void emitMega(const LLDrawInfo* info, const LLVertexBuffer* vb, U32 base_instance)
        {
            const bool ds = (info->mGLTFMaterial.notNull() && info->mGLTFMaterial->mDoubleSided);
            pushCoalescedMegaCmd(ds ? doubleCmds : singleCmds, info->mCount,
                vb->getMegaFirstIndex() + info->mOffset, vb->getMegaBaseVertex(), base_instance);
        }

        void emitFallback(LLDrawInfo* info, LLVertexBuffer*)
        {
            fallback.push_back(info);
        }
    };

    void submitUntexturedRiggedGLTFMegaDraws(
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        std::vector<LLDrawInfo*>& fallback_out,
        ScopedCullFaceState& cull_guard)
    {
        static std::vector<LLVertexBuffer::DrawElementsIndirectCommand> sMegaSingle;
        static std::vector<LLVertexBuffer::DrawElementsIndirectCommand> sMegaDouble;
        sMegaSingle.clear();
        sMegaDouble.clear();

        RiggedBaseInstanceCache cache;
        UntexRiggedGltfMegaCollector collector{ sMegaSingle, sMegaDouble, fallback_out };
        collectRiggedMegaDraws<true>(begin, end, cache, collector);

        if (sMegaSingle.empty() && sMegaDouble.empty())
        {
            return;
        }

        LLVOAvatar::bindBoneSSBO();
        LLVertexBuffer::bindMegaArenaForDraw(LLGLSLShader::sCurBoundShaderPtr->mAttributeMask);
        LLRenderPass::applyModelMatrix(static_cast<const LLMatrix4*>(nullptr));
        gGL.syncMatrices();

        if (!sMegaSingle.empty())
        {
            LLVertexBuffer::submitMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
                sMegaSingle.data(), static_cast<U32>(sMegaSingle.size()));
        }
        if (!sMegaDouble.empty())
        {
            cull_guard.setDoubleSided(true);
            LLVertexBuffer::submitMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
                sMegaDouble.data(), static_cast<U32>(sMegaDouble.size()));
        }
    }

    struct UntexRiggedGltfFallbackLess
    {
        bool operator()(const LLDrawInfo* a, const LLDrawInfo* b) const
        {
            if (a == b) return false;
            if (!a) return false;
            if (!b) return true;
            if (a->mAvatar != b->mAvatar) return ptrLess(a->mAvatar.get(), b->mAvatar.get());
            if (a->mSkinInfo != b->mSkinInfo) return ptrLess(a->mSkinInfo.get(), b->mSkinInfo.get());
            const bool da = (a->mGLTFMaterial.notNull() && a->mGLTFMaterial->mDoubleSided);
            const bool db = (b->mGLTFMaterial.notNull() && b->mGLTFMaterial->mDoubleSided);
            if (da != db) return da < db;
            if (a->mVertexBuffer.get() != b->mVertexBuffer.get()) return ptrLess(a->mVertexBuffer.get(), b->mVertexBuffer.get());
            if (a->mModelMatrix != b->mModelMatrix) return ptrLess(a->mModelMatrix, b->mModelMatrix);
            return a->mOffset < b->mOffset;
        }
    };

    struct UntexRiggedGltfCanBatch
    {
        const LLDrawInfo* first;
        const LLVertexBuffer* vb;
        const LLMatrix4* modelMat;
        bool wantDisableCull;

        bool operator()(const LLDrawInfo* next) const
        {
            const bool next_ds = (next->mGLTFMaterial.notNull() && next->mGLTFMaterial->mDoubleSided);
            return next->mAvatar == first->mAvatar
                && next->mSkinInfo == first->mSkinInfo
                && next_ds == wantDisableCull
                && next->mVertexBuffer.get() == vb
                && next->mModelMatrix == modelMat;
        }
    };

    void drawUntexturedRiggedGLTFFallback(
        LLCullResult::drawinfo_iterator begin,
        LLCullResult::drawinfo_iterator end,
        ScopedCullFaceState& cull_guard)
    {
        if (begin == end)
        {
            return;
        }

        ScopedDisableRiggedPreSkin preskin_guard;
        if (end - begin > 1)
        {
            std::sort(begin, end, UntexRiggedGltfFallbackLess{});
        }

        const LLVOAvatar* lastAvatar = nullptr;
        U64 lastMeshId = 0;
        bool skipLastSkin = false;
        BatchDrawState state;

        for (LLCullResult::drawinfo_iterator i = begin; i != end; )
        {
            LLDrawInfo* first = *i;
            LLCullResult::increment_iterator(i, end);
            if (!first || !first->mCount || !first->mVertexBuffer)
            {
                continue;
            }
            if (!LLRenderPass::uploadMatrixPalette(first->mAvatar, first->mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
            {
                continue;
            }

            const bool want_disable_cull = (first->mGLTFMaterial.notNull() && first->mGLTFMaterial->mDoubleSided);
            cull_guard.setDoubleSided(want_disable_cull);

            LLVertexBuffer* vb = first->mVertexBuffer.get();
            const LLMatrix4* model_mat = first->mModelMatrix;
            state.syncMatrixAndBuffer(model_mat, vb);

            const U32 base_inst = gGLManager.mHasRiggedSSBO ? LLVertexBuffer::sCurrentBoneBaseInstance : 0u;
            emitCoalescedDrawBatch(i, end, first, vb, state.idxStride, state.idxType, base_inst,
                UntexRiggedGltfCanBatch{ first, vb, model_mat, want_disable_cull });
        }
    }
}

//=============================
// Render Pass Implementation
//=============================
LLRenderPass::LLRenderPass(const U32 type)
: LLDrawPool(type)
{

}

LLRenderPass::~LLRenderPass()
{

}

void LLRenderPass::renderGroup(LLSpatialGroup* group, U32 type, bool texture)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    LLSpatialGroup::drawmap_elem_t& draw_info = group->mDrawMap[type];

    for (const LLPointer<LLDrawInfo>& info_ptr : draw_info)
    {
        if (LLDrawInfo* pparams = info_ptr.get())
        {
            pushBatch(*pparams, texture);
        }
    }
}

void LLRenderPass::renderRiggedGroup(LLSpatialGroup* group, U32 type, bool texture)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    LLSpatialGroup::drawmap_elem_t& draw_info = group->mDrawMap[type];
    if (draw_info.empty())
    {
        return;
    }

    ScopedDisableRiggedPreSkin preskin_guard;
    const LLVOAvatar* lastAvatar = nullptr;
    U64 lastMeshId = 0;
    bool skipLastSkin = false;

    for (const LLPointer<LLDrawInfo>& info_ptr : draw_info)
    {
        if (LLDrawInfo* pparams = info_ptr.get())
        {
            if (uploadMatrixPalette(pparams->mAvatar, pparams->mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
            {
                pushBatch(*pparams, texture);
            }
        }
    }
}

void LLRenderPass::pushBatches(U32 type, bool texture, bool batch_textures)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    if (texture)
    {
        pushTexturedStaticBatchesImpl<false>(this, type, texture, batch_textures);
    }
    else
    {
        pushUntexturedBatches(type);
    }
}

void LLRenderPass::pushUntexturedBatches(U32 type)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    pushUntexturedStaticBatchesImpl<false>(gPipeline.beginRenderMap(type), gPipeline.endRenderMap(type));
}

// Merge all untextured shadow/depth passes sharing the same shader into a single
// VB/matrix-sorted coalesced + MDI submission to eliminate cross-type draw breaks.
void LLRenderPass::pushUntexturedBatchesMulti(const U32* types, size_t num_types, bool rigged)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    if (!rigged)
    {
        pushUntexturedStaticBatchesMulti(types, num_types);
    }
    else
    {
        pushUntexturedRiggedBatchesMulti(types, num_types);
    }
}

void LLRenderPass::pushRiggedBatches(U32 type, bool texture, bool batch_textures)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;

    if (texture)
    {
        pushRiggedTexturedBatchesImpl<false>(this, type, texture, batch_textures);
    }
    else
    {
        pushUntexturedRiggedBatches(type);
    }
}

void LLRenderPass::pushUntexturedRiggedBatches(U32 type)
{
    const U32 base_type = type - 1;
    pushUntexturedBatchesMulti(&base_type, 1, true);
}

void LLRenderPass::pushMaskBatches(U32 type, bool texture, bool batch_textures)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    pushTexturedStaticBatchesImpl<true>(this, type, texture, batch_textures);
}

void LLRenderPass::pushRiggedMaskBatches(U32 type, bool texture, bool batch_textures)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    pushRiggedTexturedBatchesImpl<true>(this, type, texture, batch_textures);
}

void LLRenderPass::applyModelMatrix(const LLDrawInfo& params)
{
    applyModelMatrix(params.mModelMatrix);
}

void LLRenderPass::applyModelMatrix(const LLMatrix4* model_matrix)
{
    if (model_matrix != gGLLastMatrix)
    {
        gGLLastMatrix = model_matrix;
        gGL.matrixMode(LLRender::MM_MODELVIEW);
        gGL.loadMatrix(gGLModelView);
        if (model_matrix)
        {
            gGL.multMatrix(&model_matrix->mMatrix[0][0]);
        }
        gPipeline.mMatrixOpCount++;
    }
}

void LLRenderPass::pushBatch(LLDrawInfo& params, bool texture, bool batch_textures)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    llassert(texture);

    if (!params.mCount)
    {
        return;
    }

    // <FS:Beq> FIRE-34518 bugsplat access violation - place guard on unchecked mVertexBuffer access
    if (params.mVertexBuffer == nullptr)
    {
        LL_WARNS() << "LLRenderPass::pushBatch: params.mVertexBuffer is nullptr. drawRange skipped." << LL_ENDL;
        return;
    }
    // </FS:Beq>

    applyModelMatrix(params);

    bool tex_setup = false;

    if (batch_textures && params.mTextureList.size() > 1)
    {
        for (U32 i = 0; i < params.mTextureList.size(); ++i)
        {
            if (params.mTextureList[i].notNull())
            {
                gGL.getTexUnit(i)->bindFast(params.mTextureList[i]);
            }
        }
    }
    else
    { //not batching textures or batch has only 1 texture -- might need a texture matrix
        if (params.mTexture.notNull())
        {
            gGL.getTexUnit(0)->bindFast(params.mTexture);
            if (params.mTextureMatrix)
            {
                tex_setup = true;
                gGL.getTexUnit(0)->activate();
                gGL.matrixMode(LLRender::MM_TEXTURE);
                gGL.loadMatrix(&params.mTextureMatrix->mMatrix[0][0]);
                gPipeline.mTextureMatrixOps++;
            }
        }
        else
        {
            gGL.getTexUnit(0)->unbindFast(LLTexUnit::TT_TEXTURE);
        }
    }

    params.mVertexBuffer->setBuffer();
    params.mVertexBuffer->drawRange(LLRender::TRIANGLES, params.mStart, params.mEnd, params.mCount, params.mOffset);
    if (tex_setup)
    {
        gGL.matrixMode(LLRender::MM_TEXTURE0);
        gGL.loadIdentity();
        gGL.matrixMode(LLRender::MM_MODELVIEW);
    }
}

void LLRenderPass::pushUntexturedBatch(LLDrawInfo& params)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;

    if (!params.mCount || params.mVertexBuffer.isNull())
    {
        return;
    }

    applyModelMatrix(params);

    params.mVertexBuffer->setBuffer();
    params.mVertexBuffer->drawRange(LLRender::TRIANGLES, params.mStart, params.mEnd, params.mCount, params.mOffset);
}

// static
bool LLRenderPass::uploadMatrixPalette(LLDrawInfo& params)
{
    // upload matrix palette to shader
    return uploadMatrixPalette(params.mAvatar, params.mSkinInfo);
}

//static
bool LLRenderPass::uploadMatrixPalette(LLVOAvatar* avatar, const LLMeshSkinInfo* skinInfo) // <FS:Beq/> be defensive about UAF with skinInfo during LocalMesh
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    if (!avatar || !skinInfo)
    {
        return false;
    }
    const LLVOAvatar::MatrixPaletteCache& mpc = avatar->updateSkinInfoMatrixPalette(skinInfo);
    U32 count = mpc.mJointCount;

    if (count == 0)
    {
        //skin info not loaded yet, don't render
        return false;
    }

    LLVOAvatar::bindMatrixPaletteUBO(mpc);

    return true;
}

// Returns true if rendering should proceed
//static
bool LLRenderPass::uploadMatrixPalette(LLVOAvatar* avatar, const LLMeshSkinInfo* skinInfo, const LLVOAvatar*& lastAvatar, U64& lastMeshId, bool& skipLastSkin)// <FS:Beq/> be defensive about UAF with skinInfo during LocalMesh
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_AVATAR;

    llassert(LLGLSLShader::sCurBoundShaderPtr);

    if (!avatar || !skinInfo)
    {
        return false;
    }

    if (avatar == lastAvatar && skinInfo->mHash == lastMeshId)
    {
        return !skipLastSkin;
    }

    const LLVOAvatar::MatrixPaletteCache& mpc = avatar->updateSkinInfoMatrixPalette(skinInfo);
    U32 count = mpc.mJointCount;
    // skipLastSkin -> skin info not loaded yet, don't render
    skipLastSkin = !bool(count);
    lastAvatar = avatar;
    lastMeshId = skinInfo->mHash;

    if (!skipLastSkin)
    {
        LLVOAvatar::bindMatrixPaletteUBO(mpc);
    }

    return !skipLastSkin;
}

// Returns true if rendering should proceed
//static
bool LLRenderPass::uploadMatrixPalette(LLVOAvatar* avatar, const LLMeshSkinInfo* skinInfo, const LLVOAvatar*& lastAvatar, U64& lastMeshId, const LLGLSLShader*& /*lastAvatarShader*/, bool& skipLastSkin)// <FS:Beq/> be defensive about UAF with skinInfo during LocalMesh
{
    return uploadMatrixPalette(avatar, skinInfo, lastAvatar, lastMeshId, skipLastSkin);
}

void LLRenderPass::pushGLTFBatches(U32 type, bool textured)
{
    if (textured)
    {
        pushGLTFBatches(type);
    }
    else
    {
        pushUntexturedGLTFBatches(type);
    }
}

void LLRenderPass::pushGLTFBatches(U32 type)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    ScopedCullFaceState cull_guard;
    pushGLTFBatchesLoop<false>(gPipeline.beginRenderMap(type), gPipeline.endRenderMap(type), cull_guard);
}

void LLRenderPass::pushUntexturedGLTFBatches(U32 type)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    pushUntexturedStaticBatchesImpl<true>(gPipeline.beginRenderMap(type), gPipeline.endRenderMap(type));
}

// static
void LLRenderPass::pushGLTFBatch(LLDrawInfo& params)
{
    if (!params.mCount || params.mVertexBuffer.isNull())
    {
        return;
    }

    auto& mat = params.mGLTFMaterial;

    if (mat.notNull())
    {
        mat->bind(params.mTexture);
    }

    LLGLDisable cull_face(mat.notNull() && mat->mDoubleSided ? GL_CULL_FACE : 0);

    setupTextureMatrix(params);

    applyModelMatrix(params);

    params.mVertexBuffer->setBuffer();
    params.mVertexBuffer->drawRange(LLRender::TRIANGLES, params.mStart, params.mEnd, params.mCount, params.mOffset);

    teardownTextureMatrix(params);
}

// static
void LLRenderPass::pushUntexturedGLTFBatch(LLDrawInfo& params)
{
    if (!params.mCount || params.mVertexBuffer.isNull())
    {
        return;
    }

    auto& mat = params.mGLTFMaterial;

    LLGLDisable cull_face(mat.notNull() && mat->mDoubleSided ? GL_CULL_FACE : 0);

    applyModelMatrix(params);

    params.mVertexBuffer->setBuffer();
    params.mVertexBuffer->drawRange(LLRender::TRIANGLES, params.mStart, params.mEnd, params.mCount, params.mOffset);
}

void LLRenderPass::pushRiggedGLTFBatches(U32 type, bool textured)
{
    if (textured)
    {
        pushRiggedGLTFBatches(type);
    }
    else
    {
        pushUntexturedRiggedGLTFBatches(type);
    }
}

void LLRenderPass::pushRiggedGLTFBatches(U32 type)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    auto* begin = gPipeline.beginRenderMap(type);
    auto* end = gPipeline.endRenderMap(type);
    ScopedCullFaceState cull_guard;

    if (gGLManager.mHasRiggedSSBO && glMultiDrawElementsIndirect && LLVertexBuffer::isMegaArenaActive())
    {
        static std::vector<LLDrawInfo*> sFallbackGltf;
        sFallbackGltf.clear();
        submitRiggedGLTFMegaDraws(begin, end, sFallbackGltf, cull_guard);
        if (sFallbackGltf.empty())
        {
            return;
        }
        begin = sFallbackGltf.data();
        end = sFallbackGltf.data() + sFallbackGltf.size();
    }

    pushGLTFBatchesLoop<true>(begin, end, cull_guard);
}

void LLRenderPass::pushUntexturedRiggedGLTFBatches(U32 type)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    auto* begin = gPipeline.beginRenderMap(type);
    auto* end = gPipeline.endRenderMap(type);
    ScopedCullFaceState cull_guard;

    if (gGLManager.mHasRiggedSSBO && glMultiDrawElementsIndirect && LLVertexBuffer::isMegaArenaActive())
    {
        static std::vector<LLDrawInfo*> sFallbackUntexGltf;
        sFallbackUntexGltf.clear();
        submitUntexturedRiggedGLTFMegaDraws(begin, end, sFallbackUntexGltf, cull_guard);
        if (sFallbackUntexGltf.empty())
        {
            return;
        }
        begin = sFallbackUntexGltf.data();
        end = sFallbackUntexGltf.data() + sFallbackUntexGltf.size();
    }

    drawUntexturedRiggedGLTFFallback(begin, end, cull_guard);
}

// static
void LLRenderPass::pushRiggedGLTFBatch(LLDrawInfo& params, const LLVOAvatar*& lastAvatar, U64& lastMeshId, bool& skipLastSkin)
{
    if (uploadMatrixPalette(params.mAvatar, params.mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
    {
        ScopedDisableRiggedPreSkin preskin_guard(params.mVertexBuffer.notNull() && params.mVertexBuffer->isRiggedMegaArena());
        pushGLTFBatch(params);
    }
}

// static
void LLRenderPass::pushUntexturedRiggedGLTFBatch(LLDrawInfo& params, const LLVOAvatar*& lastAvatar, U64& lastMeshId, bool& skipLastSkin)
{
    if (uploadMatrixPalette(params.mAvatar, params.mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
    {
        ScopedDisableRiggedPreSkin preskin_guard(params.mVertexBuffer.notNull() && params.mVertexBuffer->isRiggedMegaArena());
        pushUntexturedGLTFBatch(params);
    }
}