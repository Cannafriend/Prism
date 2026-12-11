/**
 * @file lldrawpoolalpha.cpp
 * @brief LLDrawPoolAlpha class implementation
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

#include "lldrawpoolalpha.h"

#include "llglheaders.h"
#include "llviewercontrol.h"
#include "llcriticaldamp.h"
#include "llfasttimer.h"
#include "llrender.h"

#include "llcubemap.h"
#include "llsky.h"
#include "lldrawable.h"
#include "llface.h"
#include "llviewercamera.h"
#include "llviewertexturelist.h"    // For debugging
#include "llviewerobjectlist.h" // For debugging
#include "llviewerwindow.h"
#include "pipeline.h"
#include "llviewershadermgr.h"
#include "llviewerregion.h"
#include "lldrawpoolwater.h"
#include "llspatialpartition.h"
#include "llglcommonfunc.h"
#include "llvoavatar.h"
#include "gltfscenemanager.h"

#include "llenvironment.h"

bool LLDrawPoolAlpha::sShowDebugAlpha = false;
bool LLDrawPoolAlpha::sShowDebugAlphaRigged = false;

#define current_shader (LLGLSLShader::sCurBoundShaderPtr)

LLVector4 LLDrawPoolAlpha::sWaterPlane;

// minimum alpha before discarding a fragment
static const F32 MINIMUM_ALPHA = 0.004f; // ~ 1/255

// minimum alpha before discarding a fragment when rendering impostors
static const F32 MINIMUM_IMPOSTOR_ALPHA = 0.1f;

LLDrawPoolAlpha::LLDrawPoolAlpha(U32 type) :
        LLRenderPass(type), target_shader(nullptr),
        mColorSFactor(LLRender::BF_UNDEF), mColorDFactor(LLRender::BF_UNDEF),
        mAlphaSFactor(LLRender::BF_UNDEF), mAlphaDFactor(LLRender::BF_UNDEF)
{

}

LLDrawPoolAlpha::~LLDrawPoolAlpha()
{
}


void LLDrawPoolAlpha::prerender()
{
    mShaderLevel = LLViewerShaderMgr::instance()->getShaderLevel(LLViewerShaderMgr::SHADER_OBJECT);
}

S32 LLDrawPoolAlpha::getNumPostDeferredPasses()
{
    return 1;
}

// set some common parameters on the given shader to prepare for alpha rendering
static void prepare_alpha_shader(LLGLSLShader* shader, bool deferredEnvironment, F32 water_sign)
{
    static LLCachedControl<F32> displayGamma(gSavedSettings, "RenderDeferredDisplayGamma");
    F32 gamma = displayGamma;

    static LLStaticHashedString waterSign("waterSign");

    // Does this deferred shader need environment uniforms set such as sun_dir, etc. ?
    // NOTE: We don't actually need a gbuffer since we are doing forward rendering (for transparency) post deferred rendering
    // TODO: bindDeferredShader() probably should have the updating of the environment uniforms factored out into updateShaderEnvironmentUniforms()
    // i.e. shaders\class1\deferred\alphaF.glsl
    if (deferredEnvironment)
    {
        shader->mCanBindFast = false;
    }

    shader->bind();
    shader->uniform1f(LLShaderMgr::DISPLAY_GAMMA, (gamma > 0.1f) ? 1.0f / gamma : (1.0f / 2.2f));

    if (LLPipeline::sRenderingHUDs)
    { // for HUD attachments, only the pre-water pass is executed and we never want to clip anything
        LLVector4 near_clip(0, 0, -1, 0);
        shader->uniform1f(waterSign, 1.f);
        shader->uniform4fv(LLShaderMgr::WATER_WATERPLANE, 1, near_clip.mV);
    }
    else
    {
        shader->uniform1f(waterSign, water_sign);
        shader->uniform4fv(LLShaderMgr::WATER_WATERPLANE, 1, LLDrawPoolAlpha::sWaterPlane.mV);
    }

    if (LLPipeline::sImpostorRender)
    {
        shader->setMinimumAlpha(MINIMUM_IMPOSTOR_ALPHA);
    }
    else
    {
        shader->setMinimumAlpha(MINIMUM_ALPHA);
    }

    //also prepare rigged variant
    if (shader->mRiggedVariant && shader->mRiggedVariant != shader)
    {
        prepare_alpha_shader(shader->mRiggedVariant, deferredEnvironment, water_sign);
    }
}

extern bool gCubeSnapshot;

void LLDrawPoolAlpha::renderPostDeferred(S32 pass)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;

    if (LLPipeline::isWaterClip() && getType() == LLDrawPool::POOL_ALPHA_PRE_WATER)
    { // don't render alpha objects on the other side of the water plane if water is opaque
        return;
    }

    F32 water_sign = 1.f;

    if (getType() == LLDrawPool::POOL_ALPHA_PRE_WATER)
    {
        water_sign = -1.f;
    }

    if (LLPipeline::sUnderWaterRender)
    {
        water_sign *= -1.f;
    }

    // prepare shaders
    llassert(LLPipeline::sRenderDeferred);

    emissive_shader = &gDeferredEmissiveProgram;
    prepare_alpha_shader(emissive_shader, false, water_sign);

    pbr_emissive_shader = &gPBRGlowProgram;
    prepare_alpha_shader(pbr_emissive_shader, false, water_sign);


    fullbright_shader   =
        (LLPipeline::sImpostorRender) ? &gDeferredFullbrightAlphaMaskProgram :
        (LLPipeline::sRenderingHUDs) ? &gHUDFullbrightAlphaMaskAlphaProgram :
        &gDeferredFullbrightAlphaMaskAlphaProgram;
    prepare_alpha_shader(fullbright_shader, true, water_sign);

    simple_shader   =
        (LLPipeline::sImpostorRender) ? &gDeferredAlphaImpostorProgram :
        (LLPipeline::sRenderingHUDs) ? &gHUDAlphaProgram :
        &gDeferredAlphaProgram;

    prepare_alpha_shader(simple_shader, true, water_sign); //prime simple shader (loads shadow relevant uniforms)

    LLGLSLShader* materialShader = gDeferredMaterialProgram;
    for (int i = 0; i < LLMaterial::SHADER_COUNT*2; ++i)
    {
        prepare_alpha_shader(&materialShader[i], true, water_sign);
    }

    pbr_shader =
        (LLPipeline::sRenderingHUDs) ? &gHUDPBRAlphaProgram :
        &gDeferredPBRAlphaProgram;

    prepare_alpha_shader(pbr_shader, true, water_sign);

    // explicitly unbind here so render loop doesn't make assumptions about the last shader
    // already being setup for rendering
    LLGLSLShader::unbind();

    if (!LLPipeline::sRenderingHUDs)
    {
        // first pass, render rigged objects only and render to depth buffer
        forwardRender(true);
    }

    // second pass, regular forward alpha rendering
    forwardRender();

    // final pass, render to depth for depth of field effects
    if (!LLPipeline::sImpostorRender && LLPipeline::RenderDepthOfField && !gCubeSnapshot && !LLPipeline::sRenderingHUDs && getType() == LLDrawPool::POOL_ALPHA_POST_WATER)
    {
        //update depth buffer sampler
        simple_shader = fullbright_shader = &gDeferredFullbrightAlphaMaskProgram;

        simple_shader->bind();
        simple_shader->setMinimumAlpha(0.33f);

        // mask off color buffer writes as we're only writing to depth buffer
        gGL.setColorMask(false, false);

        // If the face is more than 90% transparent, then don't update the Depth buffer for Dof
        // We don't want the nearly invisible objects to cause of DoF effects
        renderAlpha(getVertexDataMask() | LLVertexBuffer::MAP_TEXTURE_INDEX | LLVertexBuffer::MAP_TANGENT | LLVertexBuffer::MAP_TEXCOORD1 | LLVertexBuffer::MAP_TEXCOORD2,
            true); // <--- discard mostly transparent faces

        gGL.setColorMask(true, false);
    }
}

void LLDrawPoolAlpha::forwardRender(bool rigged)
{
    gPipeline.enableLightsDynamic();

    LLGLSPipelineAlpha gls_pipeline_alpha;

    //enable writing to alpha for emissive effects
    gGL.setColorMask(true, true);

    bool write_depth = rigged ||
        LLDrawPoolWater::sSkipScreenCopy
        // we want depth written so that rendered alpha will
        // contribute to the alpha mask used for impostors
        || LLPipeline::sImpostorRenderAlphaDepthPass
        || getType() == LLDrawPoolAlpha::POOL_ALPHA_PRE_WATER; // needed for accurate water fog


    LLGLDepthTest depth(GL_TRUE, write_depth ? GL_TRUE : GL_FALSE);

    mColorSFactor = LLRender::BF_SOURCE_ALPHA;           // } regular alpha blend
    mColorDFactor = LLRender::BF_ONE_MINUS_SOURCE_ALPHA; // }
    mAlphaSFactor = LLRender::BF_ZERO;                         // } glow suppression
    mAlphaDFactor = LLRender::BF_ONE_MINUS_SOURCE_ALPHA;       // }
    gGL.blendFunc(mColorSFactor, mColorDFactor, mAlphaSFactor, mAlphaDFactor);

    if (rigged && mType == LLDrawPool::POOL_ALPHA_POST_WATER)
    { // draw GLTF scene to depth buffer before rigged alpha
        LL::GLTFSceneManager::instance().render(false, false);
        LL::GLTFSceneManager::instance().render(false, true);
        LL::GLTFSceneManager::instance().render(false, false, true);
        LL::GLTFSceneManager::instance().render(false, true, true);
    }

    // If the face is more than 90% transparent, then don't update the Depth buffer for Dof
    // We don't want the nearly invisible objects to cause of DoF effects
    renderAlpha(getVertexDataMask() | LLVertexBuffer::MAP_TEXTURE_INDEX | LLVertexBuffer::MAP_TANGENT | LLVertexBuffer::MAP_TEXCOORD1 | LLVertexBuffer::MAP_TEXCOORD2, false, rigged);

    gGL.setColorMask(true, false);

    if (!rigged && (LLPipeline::sRenderingHUDs || getType() == LLDrawPoolAlpha::POOL_ALPHA_POST_WATER))
    { //render "highlight alpha" on final non-rigged pass for non-HUDs (HUDs only run pre-water alpha pass)
        // NOTE -- hacky call here protected by !rigged instead of alongside "forwardRender"
        // so renderDebugAlpha is executed while gls_pipeline_alpha and depth GL state
        // variables above are still in scope
        renderDebugAlpha();
    }
}

void LLDrawPoolAlpha::renderDebugAlpha()
{
    if (sShowDebugAlpha && !gCubeSnapshot && !LLPipeline::sReflectionRender)
    {
        gHighlightProgram.bind();
        gGL.diffuseColor4f(1, 0, 0, 1);
        gGL.getTexUnit(0)->bindFast(LLViewerFetchedTexture::getSmokeImage());


        renderAlphaHighlight();

        pushUntexturedBatches(LLRenderPass::PASS_ALPHA_MASK);
        pushUntexturedBatches(LLRenderPass::PASS_ALPHA_INVISIBLE);

        // Material alpha mask
        gGL.diffuseColor4f(0, 0, 1, 1);
        pushUntexturedBatches(LLRenderPass::PASS_MATERIAL_ALPHA_MASK);
        pushUntexturedBatches(LLRenderPass::PASS_NORMMAP_MASK);
        pushUntexturedBatches(LLRenderPass::PASS_SPECMAP_MASK);
        pushUntexturedBatches(LLRenderPass::PASS_NORMSPEC_MASK);
        pushUntexturedBatches(LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK);
        pushUntexturedBatches(LLRenderPass::PASS_GLTF_PBR_ALPHA_MASK);

        gGL.diffuseColor4f(0, 1, 0, 1);
        pushUntexturedBatches(LLRenderPass::PASS_INVISIBLE);
        // <FS:Beq> FIRE-32132 et al. Allow rigged mesh transparency highlights to be toggled
        if (sShowDebugAlphaRigged)
        {
        // </FS:Beq>
        gHighlightProgram.mRiggedVariant->bind();
        gGL.diffuseColor4f(0, 1, 0, 1);// <FS:Beq/> FIRE-32132 et al. (can plain PASS_ALPHA_MASK_RIGGED exist?) paint it green if so.
        pushRiggedBatches(LLRenderPass::PASS_ALPHA_MASK_RIGGED, false);
        pushRiggedBatches(LLRenderPass::PASS_ALPHA_INVISIBLE_RIGGED, false);

        // Material alpha mask
        gGL.diffuseColor4f(0, 1, 1, 1);// <FS:Beq/> FIRE-32132 et al. Allow rigged mesh transparency highlights to be toggled
        pushRiggedBatches(LLRenderPass::PASS_MATERIAL_ALPHA_MASK_RIGGED, false);
        pushRiggedBatches(LLRenderPass::PASS_NORMMAP_MASK_RIGGED, false);
        pushRiggedBatches(LLRenderPass::PASS_SPECMAP_MASK_RIGGED, false);
        pushRiggedBatches(LLRenderPass::PASS_NORMSPEC_MASK_RIGGED, false);
        pushRiggedBatches(LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK_RIGGED, false);
        pushRiggedBatches(LLRenderPass::PASS_GLTF_PBR_ALPHA_MASK_RIGGED, false);

        gGL.diffuseColor4f(0, 1, 0, 1);
        pushRiggedBatches(LLRenderPass::PASS_INVISIBLE_RIGGED, false);
        // <FS:Beq> FIRE-32132 et al. Allow rigged mesh transparency highlights to be toggled
        }
        // </FS:Beq>
        LLGLSLShader::sCurBoundShaderPtr->unbind();
    }
}

void LLDrawPoolAlpha::renderAlphaHighlight()
{
    for (int pass = 0; pass < 2; ++pass)
    { //two passes, one rigged and one not
        const LLVOAvatar* lastAvatar = nullptr;
        U64 lastMeshId = 0;
        bool skipLastSkin = false;

        LLCullResult::sg_iterator begin = pass == 0 ? gPipeline.beginAlphaGroups() : gPipeline.beginRiggedAlphaGroups();
        LLCullResult::sg_iterator end = pass == 0 ? gPipeline.endAlphaGroups() : gPipeline.endRiggedAlphaGroups();

        for (LLCullResult::sg_iterator i = begin; i != end; ++i)
        {
            LLSpatialGroup* group = *i;
            if (group->getSpatialPartition()->mRenderByGroup &&
                !group->isDead())
            {
                LLSpatialGroup::drawmap_elem_t& draw_info = group->mDrawMap[LLRenderPass::PASS_ALPHA+pass]; // <-- hacky + pass to use PASS_ALPHA_RIGGED on second pass

                for (LLSpatialGroup::drawmap_elem_t::iterator k = draw_info.begin(); k != draw_info.end(); ++k)
                {
                    LLDrawInfo& params = **k;

                    bool rigged = (params.mAvatar != nullptr);
                    gHighlightProgram.bind(rigged);

                    if (rigged)
                    {
                        if (!uploadMatrixPalette(params.mAvatar, params.mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
                        { // failed to upload matrix palette, skip rendering
                            continue;
                        }
                    }

                    // <FS:Beq> FIRE-32132 et al. Allow rigged mesh transparency highlights to be toggled
                    if (rigged && !sShowDebugAlphaRigged)
                    {
                        // if we don't want to show rigged alpha highlights then skip
                        continue;
                    }
                    else if (rigged && sShowDebugAlphaRigged)
                    {
                        // if we do and this is rigged then use a different colour
                        gGL.diffuseColor4f(1, 0.5, 0, 1);
                    }
                    else // NB dangling else to drop through to "normal behaviour"
                    // </FS:Beq>
                    gGL.diffuseColor4f(1, 0, 0, 1);
                    LLRenderPass::applyModelMatrix(params);
                    params.mVertexBuffer->setBuffer();
                    params.mVertexBuffer->drawRange(LLRender::TRIANGLES, params.mStart, params.mEnd, params.mCount, params.mOffset);
                }
            }
        }
    }

    // make sure static version of highlight shader is bound before returning
    gHighlightProgram.bind();
}

inline bool IsFullbright(LLDrawInfo& params)
{
    return params.mFullbright;
}

inline bool IsMaterial(LLDrawInfo& params)
{
    return params.mMaterial != nullptr;
}

inline bool IsEmissive(LLDrawInfo& params)
{
    return params.mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_EMISSIVE);
}

inline void Draw(LLDrawInfo* draw, U32 mask)
{
    draw->mVertexBuffer->setBuffer();
    LLRenderPass::applyModelMatrix(*draw);
    draw->mVertexBuffer->drawRange(LLRender::TRIANGLES, draw->mStart, draw->mEnd, draw->mCount, draw->mOffset);
}

static LLViewerTexture* sAlphaLastDiffuse = nullptr;
static LLGLSLShader* sAlphaLastDiffuseShader = nullptr;

bool LLDrawPoolAlpha::TexSetup(LLDrawInfo* draw, bool use_material)
{
    bool tex_setup = false;

    if (draw->mGLTFMaterial)
    {
        sAlphaLastDiffuseShader = nullptr;
        if (draw->mTextureMatrix)
        {
            tex_setup = true;
            gGL.getTexUnit(0)->activate();
            gGL.matrixMode(LLRender::MM_TEXTURE);
            gGL.loadMatrix((GLfloat*)draw->mTextureMatrix->mMatrix);
            gPipeline.mTextureMatrixOps++;
        }
    }
    else
    {
        if (!LLPipeline::sRenderingHUDs && use_material && current_shader)
        {
            if (draw->mNormalMap)
            {
                current_shader->bindTexture(LLShaderMgr::BUMP_MAP, draw->mNormalMap);
            }

            if (draw->mSpecularMap)
            {
                current_shader->bindTexture(LLShaderMgr::SPECULAR_MAP, draw->mSpecularMap);
            }
        }
        else if (current_shader == simple_shader || current_shader == simple_shader->mRiggedVariant)
        {
            // Flat normal / white specular maps are already bound once per shader switch in renderAlpha.
        }
        if (draw->mTextureList.size() > 1)
        {
            sAlphaLastDiffuseShader = nullptr;
            for (U32 i = 0; i < draw->mTextureList.size(); ++i)
            {
                if (draw->mTextureList[i].notNull())
                {
                    gGL.getTexUnit(i)->bindFast(draw->mTextureList[i]);
                }
            }
        }
        else
        { //not batching textures or batch has only 1 texture -- might need a texture matrix
            if (draw->mTexture.notNull())
            {
                LLViewerTexture* tex = draw->mTexture.get();
                if (tex != sAlphaLastDiffuse || current_shader != sAlphaLastDiffuseShader)
                {
                    if (use_material)
                    {
                        current_shader->bindTexture(LLShaderMgr::DIFFUSE_MAP, draw->mTexture);
                    }
                    else
                    {
                        gGL.getTexUnit(0)->bindFast(draw->mTexture);
                    }
                    sAlphaLastDiffuse = tex;
                    sAlphaLastDiffuseShader = current_shader;
                }

                if (draw->mTextureMatrix)
                {
                    tex_setup = true;
                    gGL.getTexUnit(0)->activate();
                    gGL.matrixMode(LLRender::MM_TEXTURE);
                    gGL.loadMatrix((GLfloat*)draw->mTextureMatrix->mMatrix);
                    gPipeline.mTextureMatrixOps++;
                }
            }
            else
            {
                if (sAlphaLastDiffuse != nullptr || current_shader != sAlphaLastDiffuseShader)
                {
                    gGL.getTexUnit(0)->unbindFast(LLTexUnit::TT_TEXTURE);
                    sAlphaLastDiffuse = nullptr;
                    sAlphaLastDiffuseShader = current_shader;
                }
            }
        }
    }

    return tex_setup;
}

void LLDrawPoolAlpha::RestoreTexSetup(bool tex_setup)
{
    if (tex_setup)
    {
        gGL.getTexUnit(0)->activate();
        gGL.matrixMode(LLRender::MM_TEXTURE);
        gGL.loadIdentity();
        gGL.matrixMode(LLRender::MM_MODELVIEW);
    }
}

void LLDrawPoolAlpha::drawEmissive(LLDrawInfo* draw)
{
    LLGLSLShader::sCurBoundShaderPtr->uniform1f(LLShaderMgr::EMISSIVE_BRIGHTNESS, 1.f);
    draw->mVertexBuffer->setBuffer();
    draw->mVertexBuffer->drawRange(LLRender::TRIANGLES, draw->mStart, draw->mEnd, draw->mCount, draw->mOffset);
}


void LLDrawPoolAlpha::renderEmissives(std::vector<LLDrawInfo*>& emissives)
{
    sAlphaLastDiffuseShader = nullptr;
    emissive_shader->bind();
    emissive_shader->uniform1f(LLShaderMgr::EMISSIVE_BRIGHTNESS, 1.f);

    for (LLDrawInfo* draw : emissives)
    {
        bool tex_setup = TexSetup(draw, false);
        drawEmissive(draw);
        RestoreTexSetup(tex_setup);
    }
}

void LLDrawPoolAlpha::renderPbrEmissives(std::vector<LLDrawInfo*>& emissives)
{
    pbr_emissive_shader->bind();

    for (LLDrawInfo* draw : emissives)
    {
        llassert(draw->mGLTFMaterial);
        LLGLDisable cull_face(draw->mGLTFMaterial->mDoubleSided ? GL_CULL_FACE : 0);
        draw->mGLTFMaterial->bind(draw->mTexture);
        draw->mVertexBuffer->setBuffer();
        draw->mVertexBuffer->drawRange(LLRender::TRIANGLES, draw->mStart, draw->mEnd, draw->mCount, draw->mOffset);
    }
}

void LLDrawPoolAlpha::renderRiggedEmissives(std::vector<LLDrawInfo*>& emissives)
{
    sAlphaLastDiffuseShader = nullptr;
    LLGLDepthTest depth(GL_TRUE, GL_FALSE); //disable depth writes since "emissive" is additive so sorting doesn't matter
    LLGLSLShader* shader = emissive_shader->mRiggedVariant;
    shader->bind();
    shader->uniform1f(LLShaderMgr::EMISSIVE_BRIGHTNESS, 1.f);

    const LLVOAvatar* lastAvatar = nullptr;
    U64 lastMeshId = 0;
    bool skipLastSkin = false;

    for (LLDrawInfo* draw : emissives)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DRAWPOOL("Emissives");

        if (uploadMatrixPalette(draw->mAvatar, draw->mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
        {
            bool tex_setup = TexSetup(draw, false);
            drawEmissive(draw);
            RestoreTexSetup(tex_setup);
        }
    }
}

void LLDrawPoolAlpha::renderRiggedPbrEmissives(std::vector<LLDrawInfo*>& emissives)
{
    LLGLDepthTest depth(GL_TRUE, GL_FALSE); //disable depth writes since "emissive" is additive so sorting doesn't matter
    pbr_emissive_shader->bind(true);

    const LLVOAvatar* lastAvatar = nullptr;
    U64 lastMeshId = 0;
    bool skipLastSkin = false;

    for (LLDrawInfo* draw : emissives)
    {
        if (!uploadMatrixPalette(draw->mAvatar, draw->mSkinInfo, lastAvatar, lastMeshId, skipLastSkin))
        { // failed to upload matrix palette, skip rendering
            continue;
        }

        LLGLDisable cull_face(draw->mGLTFMaterial->mDoubleSided ? GL_CULL_FACE : 0);
        draw->mGLTFMaterial->bind(draw->mTexture);
        draw->mVertexBuffer->setBuffer();
        draw->mVertexBuffer->drawRange(LLRender::TRIANGLES, draw->mStart, draw->mEnd, draw->mCount, draw->mOffset);
    }
}

struct LLDrawPoolAlpha::AlphaPassState
{
    const LLVOAvatar* lastAvatar = nullptr;
    U64 lastMeshId = 0;
    const LLGLSLShader* lastAvatarShader = nullptr;
    bool skipLastSkin = false;

    U32 last_blend_src = 0xFFFFFFFF;
    U32 last_blend_dst = 0xFFFFFFFF;
    LLGLSLShader* last_uniform_shader = nullptr;
    LLVector4 last_spec_color{ -1.f, -1.f, -1.f, -1.f };
    F32 last_env_intensity = -1.f;
    F32 last_brightness = -1.f;
    bool flat_maps_bound = false;
    LLVertexBuffer* last_vb = nullptr;

    LLGLSLShader* mdiShader = nullptr;
    const LLMatrix4* mdiModelMat = nullptr;
    bool mdiFullbright = false;
    U32 mdiBlendSrc = 0xFFFFFFFF;
    U32 mdiBlendDst = 0xFFFFFFFF;
    const LLVOAvatar* mdiLastAvatar = nullptr;
    U64 mdiLastMeshId = 0;
    bool mdiLastValid = false;
    U32 mdiLastBaseInst = 0u;

    static std::vector<LLVertexBuffer::DrawElementsIndirectCommand>& mdiCmds()
    {
        static std::vector<LLVertexBuffer::DrawElementsIndirectCommand> sCmds;
        return sCmds;
    }

    static std::vector<LLVertexBuffer::RiggedDrawData>& mdiData()
    {
        static std::vector<LLVertexBuffer::RiggedDrawData> sData;
        return sData;
    }

    void resetUniformAndVbCache()
    {
        last_uniform_shader = nullptr;
        flat_maps_bound = false;
        last_vb = nullptr;
    }
};

static U64 resolveAlphaBindlessHandle(LLTexture* t)
{
    if (!t) return 0ull;
    LLImageGL* gl_t = t->getGLTexture();
    if (gl_t && gl_t->getTexName() != 0 && gl_t->getTarget() == LLTexUnit::TT_TEXTURE)
    {
        t->setActive();
        const U32 prev_tex0 = gGL.getTexUnit(0)->getCurrTexture();
        const U64 handle = gl_t->getBindlessHandle();
        if (gGL.getTexUnit(0)->getCurrTexture() != prev_tex0)
        {
            sAlphaLastDiffuseShader = nullptr;
        }
        return handle;
    }
    return 0ull;
}

void LLDrawPoolAlpha::flushAlphaMdi(AlphaPassState& state, bool rigged, LLVertexBuffer::eMegaArenaKind mega_kind)
{
    auto& cmds = AlphaPassState::mdiCmds();
    auto& data = AlphaPassState::mdiData();
    if (cmds.empty())
    {
        return;
    }
    if (current_shader != state.mdiShader)
    {
        gPipeline.bindDeferredShaderAlphaPass(*state.mdiShader);
        state.resetUniformAndVbCache();
        if (state.mdiFullbright)
        {
            S32 channel = state.mdiShader->enableTexture(LLShaderMgr::EXPOSURE_MAP);
            if (channel > -1 && gGL.getTexUnit(channel)->getCurrTexture() != gPipeline.mExposureMap.getTexture())
            {
                gGL.getTexUnit(channel)->bind(&gPipeline.mExposureMap);
            }
        }
    }
    if (state.mdiBlendSrc != state.last_blend_src || state.mdiBlendDst != state.last_blend_dst)
    {
        gGL.blendFunc((LLRender::eBlendFactor)state.mdiBlendSrc, (LLRender::eBlendFactor)state.mdiBlendDst, mAlphaSFactor, mAlphaDFactor);
        state.last_blend_src = state.mdiBlendSrc;
        state.last_blend_dst = state.mdiBlendDst;
    }
    if (gGLLastMatrix != state.mdiModelMat)
    {
        LLRenderPass::applyModelMatrix(state.mdiModelMat);
    }
    gGL.syncMatrices();
    if (rigged)
    {
        LLVOAvatar::bindBoneSSBO();
    }
    LLVertexBuffer::bindMegaArenaForDraw(current_shader->mAttributeMask, mega_kind);
    LLVertexBuffer::submitBindlessMultiDrawIndirect(LLRender::TRIANGLES, GL_UNSIGNED_SHORT,
        cmds.data(), data.data(), static_cast<U32>(cmds.size()));
    LLVertexBuffer::resetBindlessDrawData();
    cmds.clear();
    data.clear();
    state.mdiShader = nullptr;
    state.last_vb = nullptr;
    state.last_uniform_shader = nullptr;
    sAlphaLastDiffuseShader = nullptr;
}

bool LLDrawPoolAlpha::tryAccumulateAlphaMdi(AlphaPassState& state,
                                            LLDrawInfo& params,
                                            bool rigged,
                                            LLVertexBuffer::eMegaArenaKind mega_kind,
                                            bool& cull_disabled_mat,
                                            std::vector<LLDrawInfo*>& emissives,
                                            std::vector<LLDrawInfo*>& rigged_emissives)
{
    LLVertexBuffer* vb = params.mVertexBuffer.get();
    if (!vb || !(rigged ? vb->isMegaArena() : vb->isStaticMegaArena()))
    {
        return false;
    }

    LLMaterial* mat = params.mMaterial;
    LLGLSLShader* mdi_target = nullptr;
    if (mat)
    {
        llassert(params.mShaderMask < LLMaterial::SHADER_COUNT);
        mdi_target = &(gDeferredMaterialProgram[params.mShaderMask]);
    }
    else if (!params.mFullbright)
    {
        mdi_target = simple_shader;
    }
    else
    {
        mdi_target = fullbright_shader;
    }
    if (rigged && mdi_target)
    {
        mdi_target = mdi_target->mRiggedVariant;
    }
    if (!mdi_target || !mdi_target->mHasRiggedBindless)
    {
        return false;
    }

    LLTexture* dtex = params.mTexture.get();
    if (!dtex) dtex = LLViewerFetchedTexture::sWhiteImagep.get();
    const U64 dh = resolveAlphaBindlessHandle(dtex);
    const U64 nh = (mat && params.mNormalMap) ? resolveAlphaBindlessHandle(params.mNormalMap.get()) : 0ull;
    const U64 sh = (mat && params.mSpecularMap) ? resolveAlphaBindlessHandle(params.mSpecularMap.get()) : 0ull;
    if (dh == 0ull || (mat && params.mNormalMap && nh == 0ull) || (mat && params.mSpecularMap && sh == 0ull))
    {
        return false;
    }

    U32 base_inst = 0u;
    if (rigged)
    {
        if (LLVertexBuffer::isRiggedPreSkinActive())
        {
            if (!vb->isPreSkinnedThisFrame(gFrameCount))
            {
                return false;
            }
            base_inst = 0xFFFFFFFFu;
        }
        else
        {
            if (params.mAvatar != state.mdiLastAvatar || params.mSkinInfo->mHash != state.mdiLastMeshId)
            {
                const LLVOAvatar::MatrixPaletteCache& mpc = params.mAvatar->updateSkinInfoMatrixPalette(params.mSkinInfo);
                state.mdiLastAvatar = params.mAvatar;
                state.mdiLastMeshId = params.mSkinInfo->mHash;
                state.mdiLastValid = (mpc.mJointCount > 0 && mpc.mUboOffset != 0xFFFFFFFFu);
                state.mdiLastBaseInst = state.mdiLastValid ? LLVOAvatar::getBoneBaseInstance(mpc) : 0u;
            }
            if (!state.mdiLastValid)
            {
                return false;
            }
            base_inst = state.mdiLastBaseInst;
        }
    }

    auto& cmds = AlphaPassState::mdiCmds();
    auto& data = AlphaPassState::mdiData();
    if (cull_disabled_mat)
    {
        flushAlphaMdi(state, rigged, mega_kind);
        glEnable(GL_CULL_FACE);
        cull_disabled_mat = false;
    }
    const LLMatrix4* mdi_model_mat = rigged ? nullptr : params.mModelMatrix;
    if (!cmds.empty()
        && (mdi_target != state.mdiShader
            || mdi_model_mat != state.mdiModelMat
            || params.mBlendFuncSrc != state.mdiBlendSrc
            || params.mBlendFuncDst != state.mdiBlendDst))
    {
        flushAlphaMdi(state, rigged, mega_kind);
    }
    if (cmds.empty())
    {
        state.mdiShader = mdi_target;
        state.mdiModelMat = mdi_model_mat;
        state.mdiFullbright = (!mat && params.mFullbright);
        state.mdiBlendSrc = params.mBlendFuncSrc;
        state.mdiBlendDst = params.mBlendFuncDst;
    }
    if (vb->isMapped())
    {
        vb->unmapBuffer();
    }

    const U32 first_idx = vb->getMegaFirstIndex() + params.mOffset;
    const S32 base_vert = vb->getMegaBaseVertex();
    LLVertexBuffer::RiggedDrawData dd{};
    dd.diffuseLo = static_cast<U32>(dh & 0xFFFFFFFFull);
    dd.diffuseHi = static_cast<U32>(dh >> 32);
    dd.normLo = static_cast<U32>(nh & 0xFFFFFFFFull);
    dd.normHi = static_cast<U32>(nh >> 32);
    dd.specLo = static_cast<U32>(sh & 0xFFFFFFFFull);
    dd.specHi = static_cast<U32>(sh >> 32);
    const LLVector4 sc = mat ? params.mSpecColor : LLVector4(1.f, 1.f, 1.f, 1.f);
    dd.specColor[0] = sc.mV[0];
    dd.specColor[1] = sc.mV[1];
    dd.specColor[2] = sc.mV[2];
    dd.specColor[3] = sc.mV[3];
    dd.params[0] = MINIMUM_ALPHA;
    dd.params[1] = mat ? params.mEnvIntensity : 0.f;
    dd.params[2] = mat ? (params.mFullbright ? 1.f : 0.f) : 1.f;
    dd.params[3] = 0.f;

    bool merged = false;
    if (!cmds.empty())
    {
        auto& pc = cmds.back();
        const auto& pd = data.back();
        if (pc.baseVertex == base_vert
            && pc.baseInstance == base_inst
            && pc.firstIndex + pc.count == first_idx
            && memcmp(&pd, &dd, sizeof(dd)) == 0)
        {
            pc.count += params.mCount;
            merged = true;
        }
    }
    if (!merged)
    {
        cmds.push_back({ params.mCount, 1u, first_idx, base_vert, base_inst });
        data.push_back(dd);
    }

    if (getType() != LLDrawPool::POOL_ALPHA_PRE_WATER
        && vb->hasDataType(LLVertexBuffer::TYPE_EMISSIVE))
    {
        if (rigged) rigged_emissives.push_back(&params);
        else emissives.push_back(&params);
    }
    return true;
}

void LLDrawPoolAlpha::bindAlphaFaceShaderAndUniforms(AlphaPassState& state,
                                                     LLDrawInfo& params,
                                                     LLMaterial*& mat,
                                                     bool& initialized_lighting,
                                                     bool& light_enabled)
{
    LLGLTFMaterial* gltf_mat = params.mGLTFMaterial;
    if (gltf_mat && gltf_mat->mAlphaMode == LLGLTFMaterial::ALPHA_MODE_BLEND)
    {
        target_shader = pbr_shader;
        if (params.mAvatar != nullptr)
        {
            target_shader = target_shader->mRiggedVariant;
        }

        if (current_shader != target_shader)
        {
            gPipeline.bindDeferredShaderAlphaPass(*target_shader);
            state.resetUniformAndVbCache();
        }
        params.mGLTFMaterial->bind(params.mTexture);
        return;
    }

    mat = LLPipeline::sRenderingHUDs ? nullptr : params.mMaterial;
    if (params.mFullbright)
    {
        if (light_enabled || !initialized_lighting)
        {
            initialized_lighting = true;
            light_enabled = false;
        }
    }
    else if (!light_enabled || !initialized_lighting)
    {
        initialized_lighting = true;
        light_enabled = true;
    }

    if (LLPipeline::sRenderingHUDs)
    {
        target_shader = fullbright_shader;
    }
    else if (mat)
    {
        llassert(params.mShaderMask < LLMaterial::SHADER_COUNT);
        target_shader = &(gDeferredMaterialProgram[params.mShaderMask]);
    }
    else
    {
        target_shader = params.mFullbright ? fullbright_shader : simple_shader;
    }

    if (params.mAvatar != nullptr)
    {
        llassert(target_shader->mRiggedVariant != nullptr);
        target_shader = target_shader->mRiggedVariant;
    }

    if (current_shader != target_shader)
    {
        gPipeline.bindDeferredShaderAlphaPass(*target_shader);
        state.resetUniformAndVbCache();

        if (params.mFullbright)
        {
            S32 channel = target_shader->enableTexture(LLShaderMgr::EXPOSURE_MAP);
            if (channel > -1 && gGL.getTexUnit(channel)->getCurrTexture() != gPipeline.mExposureMap.getTexture())
            {
                gGL.getTexUnit(channel)->bind(&gPipeline.mExposureMap);
            }
        }
    }

    LLVector4 spec_color(1, 1, 1, 1);
    F32 env_intensity = 0.0f;
    F32 brightness = 1.0f;
    if (mat)
    {
        spec_color = params.mSpecColor;
        env_intensity = params.mEnvIntensity;
        brightness = params.mFullbright ? 1.f : 0.f;
    }

    if (current_shader)
    {
        const bool shader_changed = (current_shader != state.last_uniform_shader);
        if (shader_changed || spec_color != state.last_spec_color)
        {
            current_shader->uniform4f(LLShaderMgr::SPECULAR_COLOR, spec_color.mV[VRED], spec_color.mV[VGREEN], spec_color.mV[VBLUE], spec_color.mV[VALPHA]);
            state.last_spec_color = spec_color;
        }
        if (shader_changed || env_intensity != state.last_env_intensity)
        {
            current_shader->uniform1f(LLShaderMgr::ENVIRONMENT_INTENSITY, env_intensity);
            state.last_env_intensity = env_intensity;
        }
        if (shader_changed || brightness != state.last_brightness)
        {
            current_shader->uniform1f(LLShaderMgr::EMISSIVE_BRIGHTNESS, brightness);
            state.last_brightness = brightness;
        }
        state.last_uniform_shader = current_shader;
    }
}

void LLDrawPoolAlpha::renderAlphaGroupEmissives(AlphaPassState& state,
                                                bool rigged,
                                                LLVertexBuffer::eMegaArenaKind mega_kind,
                                                std::vector<LLDrawInfo*>& emissives,
                                                std::vector<LLDrawInfo*>& rigged_emissives,
                                                std::vector<LLDrawInfo*>& pbr_emissives,
                                                std::vector<LLDrawInfo*>& pbr_rigged_emissives,
                                                bool& light_enabled)
{
    if (!AlphaPassState::mdiCmds().empty())
    {
        flushAlphaMdi(state, rigged, mega_kind);
    }
    gPipeline.enableLightsDynamic();

    // install glow-accumulating blend mode: don't touch color, add to alpha (glow)
    gGL.blendFunc(LLRender::BF_ZERO, LLRender::BF_ONE, LLRender::BF_ONE, LLRender::BF_ONE);

    bool rebind = false;
    LLGLSLShader* lastShader = current_shader;
    if (!emissives.empty())
    {
        light_enabled = true;
        renderEmissives(emissives);
        rebind = true;
    }
    if (!pbr_emissives.empty())
    {
        light_enabled = true;
        renderPbrEmissives(pbr_emissives);
        rebind = true;
    }
    if (!rigged_emissives.empty())
    {
        light_enabled = true;
        renderRiggedEmissives(rigged_emissives);
        rebind = true;
    }
    if (!pbr_rigged_emissives.empty())
    {
        light_enabled = true;
        renderRiggedPbrEmissives(pbr_rigged_emissives);
        rebind = true;
    }

    gGL.blendFunc(mColorSFactor, mColorDFactor, mAlphaSFactor, mAlphaDFactor);
    if (lastShader && rebind)
    {
        lastShader->bind();
    }
    state.last_blend_src = 0xFFFFFFFF;
    state.last_blend_dst = 0xFFFFFFFF;
    state.resetUniformAndVbCache();
}

void LLDrawPoolAlpha::renderAlpha(U32 mask, bool depth_only, bool rigged)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_DRAWPOOL;
    sAlphaLastDiffuseShader = nullptr;
    gPipeline.beginAlphaPassShaderCache();
    bool initialized_lighting = false;
    bool light_enabled = true;

    AlphaPassState state;

    static LLCachedControl<bool> sUseAlphaMDI(gSavedSettings, "RenderUseAlphaMDI", true);
    const bool use_alpha_mdi = sUseAlphaMDI && !LLPipeline::sRenderingHUDs && !depth_only && !LLPipeline::sImpostorRender
        && gGLManager.mHasRiggedSSBO && gGLManager.mHasBindlessTexture && glMultiDrawElementsIndirect
        && (rigged ? LLVertexBuffer::isMegaArenaActive() : LLVertexBuffer::isStaticMegaArenaActive());
    const LLVertexBuffer::eMegaArenaKind alpha_mega_kind = rigged ? LLVertexBuffer::MEGA_RIGGED : LLVertexBuffer::MEGA_STATIC;
    AlphaPassState::mdiCmds().clear();
    AlphaPassState::mdiData().clear();

    LLCullResult::sg_iterator begin = rigged ? gPipeline.beginRiggedAlphaGroups() : gPipeline.beginAlphaGroups();
    LLCullResult::sg_iterator end = rigged ? gPipeline.endRiggedAlphaGroups() : gPipeline.endAlphaGroups();

    F32 water_height = LLEnvironment::instance().getWaterHeight();
    bool above_water = getType() == LLDrawPool::POOL_ALPHA_POST_WATER;
    if (LLPipeline::sUnderWaterRender)
    {
        above_water = !above_water;
    }

    static std::vector<LLDrawInfo*> emissives;
    static std::vector<LLDrawInfo*> rigged_emissives;
    static std::vector<LLDrawInfo*> pbr_emissives;
    static std::vector<LLDrawInfo*> pbr_rigged_emissives;

    for (LLCullResult::sg_iterator i = begin; i != end; ++i)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DRAWPOOL("renderAlpha - group");
        LLSpatialGroup* group = *i;
        llassert(group);
        llassert(group->getSpatialPartition());

        if (!group->getSpatialPartition()->mRenderByGroup || group->isDead())
        {
            continue;
        }

        LLSpatialBridge* bridge = group->getSpatialPartition()->asBridge();
        const LLVector4a* ext = bridge ? bridge->getSpatialExtents() : group->getExtents();
        if (!LLPipeline::sRenderingHUDs)
        {
            if (above_water ? (ext[1].getF32ptr()[2] < water_height) : (ext[0].getF32ptr()[2] > water_height))
            {
                continue;
            }
        }

        const bool is_particle_or_hud_particle =
            group->getSpatialPartition()->mPartitionType == LLViewerRegion::PARTITION_PARTICLE ||
            group->getSpatialPartition()->mPartitionType == LLViewerRegion::PARTITION_HUD_PARTICLE;

        // <FS:LO> Dont suspend partical processing while particles are hidden, just skip over drawing them
        if (!gPipeline.sRenderParticles && is_particle_or_hud_particle)
        {
            continue;
        }
        // </FS:LO>

        emissives.resize(0);
        rigged_emissives.resize(0);
        pbr_emissives.resize(0);
        pbr_rigged_emissives.resize(0);

        const bool disable_cull = is_particle_or_hud_particle;
        if (disable_cull && !AlphaPassState::mdiCmds().empty())
        {
            flushAlphaMdi(state, rigged, alpha_mega_kind);
        }
        LLGLDisable cull(disable_cull ? GL_CULL_FACE : 0);

        LLSpatialGroup::drawmap_elem_t& draw_info = rigged ? group->mDrawMap[LLRenderPass::PASS_ALPHA_RIGGED] : group->mDrawMap[LLRenderPass::PASS_ALPHA];
        bool cull_disabled_mat = false;

        const auto k_end = draw_info.end();
        for (LLSpatialGroup::drawmap_elem_t::iterator k = draw_info.begin(); k != k_end; ++k)
        {
#if defined(_MSC_VER)
            if (k + 2 < k_end)
            {
                LLDrawInfo* pf = *(k + 2);
                _mm_prefetch(reinterpret_cast<const char*>(pf), _MM_HINT_T0);
                if (pf)
                {
                    _mm_prefetch(reinterpret_cast<const char*>(pf->mVertexBuffer.get()), _MM_HINT_T0);
                }
            }
#endif
            LLDrawInfo& params = **k;
            if ((bool)params.mAvatar != rigged)
            {
                continue;
            }

            LL_PROFILE_ZONE_NAMED_CATEGORY_DRAWPOOL("ra - push batch");

            LLMaterial* mat = nullptr;
            LLGLTFMaterial* gltf_mat = params.mGLTFMaterial;

            // Fast path: order-preserving Bindless MDI for non-GLTF Mega-Arena alpha faces
            if (use_alpha_mdi && !disable_cull && gltf_mat == nullptr
                && (!rigged || params.mModelMatrix == nullptr)
                && params.mTextureMatrix == nullptr
                && params.mTextureList.size() <= 1
                && (!rigged || params.mSkinInfo != nullptr)
                && (params.mBlendFuncSrc == LLRender::BF_SOURCE_ALPHA || params.mBlendFuncDst == LLRender::BF_SOURCE_ALPHA)
                && tryAccumulateAlphaMdi(state, params, rigged, alpha_mega_kind, cull_disabled_mat, emissives, rigged_emissives))
            {
                continue;
            }

            if (!AlphaPassState::mdiCmds().empty())
            {
                flushAlphaMdi(state, rigged, alpha_mega_kind);
            }

            if (params.mModelMatrix != gGLLastMatrix)
            {
                LLRenderPass::applyModelMatrix(params);
            }

            const bool want_disable_cull = (gltf_mat && gltf_mat->mDoubleSided);
            if (!disable_cull && want_disable_cull != cull_disabled_mat)
            {
                if (want_disable_cull) glDisable(GL_CULL_FACE);
                else glEnable(GL_CULL_FACE);
                cull_disabled_mat = want_disable_cull;
            }

            bindAlphaFaceShaderAndUniforms(state, params, mat, initialized_lighting, light_enabled);

            const bool disable_preskin = (params.mAvatar != nullptr && LLVertexBuffer::isRiggedPreSkinActive());
            if (disable_preskin)
            {
                LLVertexBuffer::setRiggedPreSkinActive(false);
                state.last_vb = nullptr;
            }
            struct RestorePreSkin
            {
                bool active;
                ~RestorePreSkin()
                {
                    if (active)
                    {
                        LLVertexBuffer::setRiggedPreSkinActive(true);
                    }
                }
            } restore_preskin{ disable_preskin };

            if (params.mAvatar && !uploadMatrixPalette(params.mAvatar, params.mSkinInfo, state.lastAvatar, state.lastMeshId, state.lastAvatarShader, state.skipLastSkin))
            {
                continue;
            }

            if (!mat && !gltf_mat && (current_shader == simple_shader || current_shader == simple_shader->mRiggedVariant))
            {
                if (!state.flat_maps_bound)
                {
                    current_shader->bindTexture(LLShaderMgr::BUMP_MAP, LLViewerFetchedTexture::sFlatNormalImagep);
                    current_shader->bindTexture(LLShaderMgr::SPECULAR_MAP, LLViewerFetchedTexture::sWhiteImagep);
                    state.flat_maps_bound = true;
                }
            }
            else if (mat)
            {
                state.flat_maps_bound = false;
            }

            bool tex_setup = TexSetup(&params, (mat != nullptr));

            if (params.mBlendFuncSrc != state.last_blend_src || params.mBlendFuncDst != state.last_blend_dst)
            {
                gGL.blendFunc((LLRender::eBlendFactor)params.mBlendFuncSrc, (LLRender::eBlendFactor)params.mBlendFuncDst, mAlphaSFactor, mAlphaDFactor);
                state.last_blend_src = params.mBlendFuncSrc;
                state.last_blend_dst = params.mBlendFuncDst;
            }

            bool reset_minimum_alpha = false;
            if (!LLPipeline::sImpostorRender &&
                params.mBlendFuncDst != LLRender::BF_SOURCE_ALPHA &&
                params.mBlendFuncSrc != LLRender::BF_SOURCE_ALPHA)
            {
                current_shader->setMinimumAlpha(0.f);
                reset_minimum_alpha = true;
            }

            LLVertexBuffer* vb = params.mVertexBuffer.get();
            if (vb != state.last_vb)
            {
                vb->setBuffer();
                state.last_vb = vb;
            }
            vb->drawRange(LLRender::TRIANGLES, params.mStart, params.mEnd, params.mCount, params.mOffset);
            stop_glerror();

            if (reset_minimum_alpha)
            {
                current_shader->setMinimumAlpha(MINIMUM_ALPHA);
            }

            if (getType() != LLDrawPool::POOL_ALPHA_PRE_WATER &&
                params.mVertexBuffer->hasDataType(LLVertexBuffer::TYPE_EMISSIVE))
            {
                if (params.mAvatar != nullptr)
                {
                    (params.mGLTFMaterial.isNull() ? rigged_emissives : pbr_rigged_emissives).push_back(&params);
                }
                else
                {
                    (params.mGLTFMaterial.isNull() ? emissives : pbr_emissives).push_back(&params);
                }
            }

            if (tex_setup)
            {
                gGL.getTexUnit(0)->activate();
                gGL.matrixMode(LLRender::MM_TEXTURE);
                gGL.loadIdentity();
                gGL.matrixMode(LLRender::MM_MODELVIEW);
            }
        }

        if (cull_disabled_mat)
        {
            glEnable(GL_CULL_FACE);
        }

        if (!depth_only && (!emissives.empty() || !pbr_emissives.empty() || !rigged_emissives.empty() || !pbr_rigged_emissives.empty()))
        {
            renderAlphaGroupEmissives(state, rigged, alpha_mega_kind, emissives, rigged_emissives, pbr_emissives, pbr_rigged_emissives, light_enabled);
        }
    }

    if (!AlphaPassState::mdiCmds().empty())
    {
        flushAlphaMdi(state, rigged, alpha_mega_kind);
    }

    gGL.setSceneBlendType(LLRender::BT_ALPHA);
    LLVertexBuffer::unbind();

    if (!light_enabled)
    {
        gPipeline.enableLightsDynamic();
    }
}
