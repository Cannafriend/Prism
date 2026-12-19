/**
 * @file LLHeroProbeManager.cpp
 * @brief LLHeroProbeManager class implementation
 *
 * $LicenseInfo:firstyear=2022&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2022, Linden Research, Inc.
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

#include "llheroprobemanager.h"
#include "llreflectionmapmanager.h"
#include "llviewercamera.h"
#include "llspatialpartition.h"
#include "llviewerregion.h"
#include "pipeline.h"
#include "llviewershadermgr.h"
#include "llviewercontrol.h"
#include "llenvironment.h"
#include "llstartup.h"
#include "llagent.h"
#include "llagentcamera.h"
#include "llviewerwindow.h"
#include "llviewerjoystick.h"
#include "llviewermediafocus.h"

extern bool gCubeSnapshot;
extern bool gTeleportDisplay;

// get the next highest power of two of v (or v if v is already a power of two)
//defined in llvertexbuffer.cpp
extern U32 nhpo2(U32 v);

LLHeroProbeManager::LLHeroProbeManager()
{
}

LLHeroProbeManager::~LLHeroProbeManager()
{
    cleanup();

    mHeroVOList.clear();
    mNearestHero = nullptr;
}

// helper class to seed octree with probes
void LLHeroProbeManager::update()
{
    if (!LLPipeline::RenderMirrors || !LLPipeline::sReflectionProbesEnabled || gTeleportDisplay || LLStartUp::getStartupState() < STATE_STARTED)
    {
        return;
    }

    // Part of a hacky workaround to fix #3331.
    // For some reason clearing shaders will cause mirrors to actually work.
    // There's likely some deeper state issue that needs to be resolved.
    // - Geenz 2025-02-25
    // <FS:Beq> [FIRE-35007][#3331] mirrors not working after relog. hack no longer needed.
    // if (!mInitialized && LLStartUp::getStartupState() > STATE_PRECACHE)
    // {
    //     LLViewerShaderMgr::instance()->clearShaderCache();
    //     LLViewerShaderMgr::instance()->setShaders();
    //     mInitialized = true;
    // }
    // </FS:Beq>

    LL_PROFILE_ZONE_SCOPED_CATEGORY_DISPLAY;
    LL_PROFILE_GPU_ZONE("hero manager update");
    llassert(!gCubeSnapshot); // assert a snapshot is not in progress
    if (LLAppViewer::instance()->logoutRequestSent())
    {
        return;
    }

    initReflectionMaps();

    llassert(mProbes[0] == mDefaultProbe);

    LLVector4a probe_pos;
    LLVector3 camera_pos = LLViewerCamera::instance().mOrigin;
    bool       probe_present = false;
    LLQuaternion cameraOrientation = LLViewerCamera::instance().getQuaternion();
    LLVector3    cameraDirection   = LLVector3::z_axis * cameraOrientation;

    if (mHeroVOList.size() > 0)
    {
        // Find our nearest hero candidate.
        float last_distance = 99999.f;
        float camera_center_distance = 99999.f;
        mNearestHero = nullptr;
        for (auto vo : mHeroVOList)
        {
            if (vo && !vo->isDead() && vo->mDrawable.notNull() && vo->isReflectionProbe() && vo->getReflectionProbeIsBox())
            {
                float distance = (LLViewerCamera::instance().getOrigin() - vo->getPositionAgent()).magVec();
                float center_distance = cameraDirection * (vo->getPositionAgent() - camera_pos);

                const F32 max_hero_dist = llmin(LLViewerCamera::instance().getFar(),
                    llmax(4.f, mDefaultProbe->mDistance) + vo->getScale().magVec() * 0.5f);
                if (distance > max_hero_dist)
                    continue;

                if (LLPipeline::sUseOcclusion > 1 && !vo->mDrawable->isRecentlyVisible())
                    continue;

                LLVector4a center;
                center.load3(vo->getPositionAgent().mV);
                LLVector4a size;

                size.load3(vo->getScale().mV);

                bool visible = LLViewerCamera::instance().AABBInFrustum(center, size);

                // <FS:Beq> Check if the reflection normal (Z-Up axis) is facing towards the camera
                auto reflection_normal = LLVector3(0, 0, 1);
                if(visible)
                {
                    vo->mDrawable->getWorldRotation();
                    reflection_normal *= vo->mDrawable->getWorldRotation();
                    reflection_normal.normalize();
                    LLVector3 offset = camera_pos - vo->getPositionAgent();
                    visible  = (reflection_normal * offset >= 0.0);
                }
                // </FS:Beq>

                if (distance < last_distance && center_distance < camera_center_distance && visible)
                {
                    probe_present = true;
                    mNearestHero = vo;
                    mMirrorNormal = reflection_normal;
                    last_distance = distance;
                    camera_center_distance = center_distance;
                }
            }
            else
            {
                unregisterViewerObject(vo);
            }
        }

        // Don't even try to do anything if we didn't find a single mirror present.
        if (!probe_present)
            return;

        if (mNearestHero != nullptr && !mNearestHero->isDead() && mNearestHero->mDrawable.notNull())
        {
            LLVector3 hero_pos = mNearestHero->getPositionAgent();
            // <FS:Beq> let's not redo work we already did
            // LLVector3 face_normal = LLVector3(0, 0, 1);

            // face_normal *= mNearestHero->mDrawable->getWorldRotation();
            // face_normal.normalize();
            const LLVector3 face_normal = mMirrorNormal; // this is redundant could use mMirrorNormal but as the code following is likely to change this might make merges simpler.
            // </FS:Beq>

            LLVector3 offset = camera_pos - hero_pos;
            LLVector3 project = face_normal * (offset * face_normal);
            LLVector3 reject  = offset - project;
            LLVector3 point   = (reject - project) + hero_pos;

            // Negated normal for LLCamera::AABBInFrustum CPU culling of behind-mirror geometry
            mCurrentClipPlane.setVec(hero_pos, -face_normal);
            mMirrorPosition = hero_pos;

            probe_pos.load3(point.mV);

            mProbes[0]->mOrigin = probe_pos;
            mProbes[0]->mRadius = mNearestHero->getScale().magVec() * 0.5f;
        }
        else
        {
            mNearestHero = nullptr;
            mDefaultProbe->mViewerObject = nullptr;
            mPlanarValid = false;
        }

        mHeroProbeStrength = 1;
    }
    else
    {
        mNearestHero = nullptr;
        mDefaultProbe->mViewerObject = nullptr;
        mPlanarValid = false;
    }
}

void LLHeroProbeManager::ensurePlanarTexture(U32 width, U32 height)
{
    if (width == 0 || height == 0)
    {
        return;
    }

    static LLCachedControl<bool> render_hdr(gSavedSettings, "RenderHDREnabled", true);
    const bool hdr = render_hdr();

    if (mPlanarTexture != 0 && mPlanarWidth == width && mPlanarHeight == height && mPlanarHDR == hdr)
    {
        return;
    }

    if (mPlanarTexture != 0)
    {
        LLImageGL::deleteTextures(1, &mPlanarTexture);
        mPlanarTexture = 0;
    }

    mPlanarWidth = width;
    mPlanarHeight = height;
    mPlanarHDR = hdr;
    mPlanarValid = false;

    const U32 max_dim = llmax(width, height);
    mMipCount = llmax(1u, static_cast<U32>(log2f(static_cast<F32>(max_dim)) + 0.5f));
    mMaxProbeLOD = static_cast<F32>(mMipCount) - 1.f;

    LLImageGL::generateTextures(1, &mPlanarTexture);
    gGL.getTexUnit(0)->bindManual(LLTexUnit::TT_TEXTURE, mPlanarTexture, true);

    const GLint internal_fmt = hdr ? GL_R11F_G11F_B10F : GL_RGB8;
    U32 mip = 0;
    U32 mw = width;
    U32 mh = height;
    while (true)
    {
        glTexImage2D(GL_TEXTURE_2D, mip, internal_fmt, mw, mh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        if (mw == 1 && mh == 1)
        {
            break;
        }
        mw = llmax(1u, mw / 2);
        mh = llmax(1u, mh / 2);
        ++mip;
    }

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
}

void LLHeroProbeManager::renderProbes()
{
    if (!LLPipeline::RenderMirrors || !LLPipeline::sReflectionProbesEnabled || gTeleportDisplay ||
        LLStartUp::getStartupState() < STATE_STARTED)
    {
        return;
    }

    static LLCachedControl<S32> sDetail(gSavedSettings, "RenderHeroReflectionProbeDetail", -1);
    static LLCachedControl<S32> sUpdateRate(gSavedSettings, "RenderHeroProbeUpdateRate", 0);

    const F32 near_clip = 0.01f;
    if (mNearestHero != nullptr && !mNearestHero->isDead() &&
        !gTeleportDisplay && !gDisconnected && !LLAppViewer::instance()->logoutRequestSent())
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("hpmu - planar");

        S32 rate = sUpdateRate;
        // 1 = Ultra (every frame), 2 = High (every 2nd), 3 = Medium (every 3rd), 6 = Low (every 6th)
        if (rate < 1)
        {
            rate = 1;
        }
        else if (rate > 3)
        {
            rate = 6;
        }

        // Pace Ultra (rate == 1) planar mirror updates to every 2nd frame (30+Hz) when stationary
        // or when smoothed frame time indicates GPU load (with hysteresis to prevent frame-time oscillation).
        static LLVector3 sLastMirrorCamOrig(0.f, 0.f, 0.f);
        static LLVector3 sLastMirrorCamAt(0.f, 0.f, 0.f);
        static bool sLastMirrorCamInit = false;
        static F32 sSmoothedFrameDt = 0.016f;
        static bool sMirrorPacedByLoad = false;
        sSmoothedFrameDt = sSmoothedFrameDt * 0.9f + llclamp(static_cast<F32>(gFrameTimeSeconds), 0.001f, 0.1f) * 0.1f;
        if (!sMirrorPacedByLoad && sSmoothedFrameDt > 0.0155f)
        {
            sMirrorPacedByLoad = true;
        }
        else if (sMirrorPacedByLoad && sSmoothedFrameDt < 0.0125f)
        {
            sMirrorPacedByLoad = false;
        }
        const LLViewerCamera& cur_cam = LLViewerCamera::instance();
        const LLVector3 cam_orig = cur_cam.getOrigin();
        const LLVector3 cam_at = cur_cam.getAtAxis();
        const bool cam_moved = !sLastMirrorCamInit
            || dist_vec_squared(cam_orig, sLastMirrorCamOrig) > 0.0001f
            || dist_vec_squared(cam_at, sLastMirrorCamAt) > 0.00001f;
        const U32 eff_rate = (rate == 1 && (!cam_moved || sMirrorPacedByLoad)) ? 2u : static_cast<U32>(rate);

        const bool should_render = (!mPlanarValid) || ((gFrameCount % eff_rate) == 0);
        if (should_render && !mProbes.empty() && !mProbes[0].isNull())
        {
            sLastMirrorCamOrig = cam_orig;
            sLastMirrorCamAt = cam_at;
            sLastMirrorCamInit = true;
            LLRenderTarget* screen_rt = &gPipeline.mHeroProbeRT.screen;
            if (screen_rt->isComplete())
            {
                const U32 rt_w = screen_rt->getWidth();
                const U32 rt_h = screen_rt->getHeight();
                ensurePlanarTexture(rt_w, rt_h);

                if (mPlanarTexture != 0)
                {
                    // Construct right-handed reflected planar camera from current main camera:
                    // flipping ref_left restores det = +1 so GL_CCW winding & backface culling stay intact.
                    const LLViewerCamera& main_cam = LLViewerCamera::instance();
                    const LLVector3& N = mMirrorNormal;
                    auto reflect_vec = [&N](const LLVector3& v) -> LLVector3
                    {
                        return v - N * (2.f * (v * N));
                    };

                    LLVector3 ref_at   = reflect_vec(main_cam.getAtAxis());
                    LLVector3 ref_left = -reflect_vec(main_cam.getLeftAxis());
                    LLVector3 ref_up   = reflect_vec(main_cam.getUpAxis());
                    ref_at.normVec();
                    ref_left.normVec();
                    ref_up = ref_at % ref_left;
                    ref_up.normVec();
                    ref_left = ref_up % ref_at;
                    ref_left.normVec();

                    const LLVector3 ref_origin(mProbes[0]->mOrigin);
                    const F32 main_aspect = main_cam.getAspect();
                    // 6% FOV pad prevents normal-mapped / slightly bumpy mirrors from hitting planar border
                    const F32 padded_tan_y = tanf(main_cam.getView() * 0.5f) * 1.06f;
                    const F32 planar_fov_y = 2.f * atanf(padded_tan_y);

                    const bool dynamic = mNearestHero->getReflectionProbeIsDynamic() && (sDetail() != 0);
                    const bool radiance_pass = gPipeline.mReflectionMapManager.isRadiancePass();
                    gPipeline.mReflectionMapManager.mRadiancePass = true;
                    mRenderingMirror = true;

                    gPipeline.mRT = &gPipeline.mHeroProbeRT;
                    F32 actual_tan_x = 1.f;
                    F32 actual_tan_y = 1.f;
                    const bool rendered = gViewerWindow->planarSnapshot(
                        ref_origin,
                        ref_at,
                        ref_left,
                        ref_up,
                        planar_fov_y,
                        main_aspect,
                        near_clip,
                        dynamic,
                        actual_tan_x,
                        actual_tan_y,
                        true,
                        mCurrentClipPlane);
                    gPipeline.mRT = &gPipeline.mMainRT;

                    mRenderingMirror = false;
                    gPipeline.mReflectionMapManager.mRadiancePass = radiance_pass;

                    if (rendered && actual_tan_x > 1e-5f && actual_tan_y > 1e-5f)
                    {
                        LL_PROFILE_GPU_ZONE("hero planar copy+mip");
                        screen_rt->bindTarget();
                        gGL.getTexUnit(0)->bindManual(LLTexUnit::TT_TEXTURE, mPlanarTexture, true);
                        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, static_cast<GLsizei>(rt_w), static_cast<GLsizei>(rt_h));
                        glGenerateMipmap(GL_TEXTURE_2D);
                        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
                        screen_rt->flush();

                        const LLVector3 ref_right = -ref_left;
                        const LLVector3 scaled_right = ref_right * (1.f / actual_tan_x);
                        const LLVector3 scaled_up    = ref_up    * (1.f / actual_tan_y);

                        mPlanarRight.set(scaled_right.mV[VX], scaled_right.mV[VY], scaled_right.mV[VZ], 0.f);
                        mPlanarUp.set(scaled_up.mV[VX], scaled_up.mV[VY], scaled_up.mV[VZ], 0.f);
                        mPlanarAt.set(ref_at.mV[VX], ref_at.mV[VY], ref_at.mV[VZ], 1.f);
                        mPlanarValid = true;
                    }
                }
            }
        }

        mProbes[0]->mViewerObject = mNearestHero;
        mProbes[0]->autoAdjustOrigin();
    }
}

void LLHeroProbeManager::updateUniforms()
{
    if (!gPipeline.RenderMirrors)
    {
        return;
    }

    LL_PROFILE_ZONE_SCOPED_CATEGORY_DISPLAY;
    LL_PROFILE_GPU_ZONE("hpmu - uniforms")

    LLMatrix4a modelview;
    modelview.loadu(gGLModelView);
    LLVector4a oa; // scratch space for transformed origin
    oa.set(0, 0, 0, 0);
    mHeroData.heroProbeCount = 1;

    if (mNearestHero != nullptr && !mNearestHero->isDead())
    {
        if (mNearestHero->getReflectionProbeIsBox())
        {
            LLVector3 s = mNearestHero->getScale().scaledVec(LLVector3(0.5f, 0.5f, 0.5f));
            mProbes[0]->mRadius = s.magVec();
        }
        else
        {
            mProbes[0]->mRadius = mNearestHero->getScale().mV[0] * 0.5f;
        }

        modelview.affineTransform(mProbes[0]->mOrigin, oa);
        mHeroData.heroShape = 0;
        if (!mProbes[0]->getBox(mHeroData.heroBox))
        {
            mHeroData.heroShape = 1;
        }

        mHeroData.heroSphere.set(oa.getF32ptr());
        mHeroData.heroSphere.mV[3] = mProbes[0]->mRadius;
    }

    mHeroData.heroMipCount = static_cast<GLint>(mMipCount);
    mHeroData.heroPlanarRight = mPlanarRight;
    mHeroData.heroPlanarUp    = mPlanarUp;
    mHeroData.heroPlanarAt    = mPlanarAt;
    mHeroData.heroPlanarAt.mV[VW] = (mPlanarValid && mNearestHero != nullptr && !mNearestHero->isDead()) ? 1.f : 0.f;
}

void LLHeroProbeManager::renderDebug()
{
    gDebugProgram.bind();
    // <FS:Beq> Add a bit more metadata to the probe debug view
    std::map<LLSpatialGroup*, int>  groupCount;
    std::map<LLViewerObject*, int>  objCount;
    std::map<F32*,            int>  locCount;

    for (LLReflectionMap* probe : mProbes)
    {
        if (!probe->isRelevant()) continue;
        groupCount[ probe->mGroup ]++;
        objCount[ probe->mViewerObject ]++;
        locCount[ probe->mOrigin.getF32ptr() ]++;
    }
    // </FS:Beq>
    for (auto& probe : mProbes)
    {
        renderReflectionProbe(probe, groupCount, objCount, locCount);    // <FS:Beq/> Add a bit more metadata to the probe debug view
    }

    gDebugProgram.unbind();
}


void LLHeroProbeManager::initReflectionMaps()
{
    U32 count = LL_MAX_HERO_PROBE_COUNT;

    if ((mDefaultProbe.isNull() || mReflectionProbeCount != count || mReset) && LLPipeline::RenderMirrors)
    {
        if (mReset)
        {
            cleanup();
        }

        mReset = false;
        mReflectionProbeCount = count;
        mProbeResolution      = gSavedSettings.getS32("RenderHeroProbeResolution");
        mMipCount             = llmax(1u, static_cast<U32>(log2f(static_cast<F32>(mProbeResolution)) + 0.5f));
        mMaxProbeLOD          = static_cast<F32>(mMipCount) - 1.f;

        if (mDefaultProbe.isNull())
        {
            llassert(mProbes.empty()); // default probe MUST be the first probe created
            mDefaultProbe = new LLReflectionMap();
            mProbes.push_back(mDefaultProbe);
        }

        llassert(mProbes[0] == mDefaultProbe);

        mDefaultProbe->mCubeIndex = 0;
        mDefaultProbe->mCubeArray = nullptr;
        mDefaultProbe->mDistance  = gSavedSettings.getF32("RenderHeroProbeDistance");
        mDefaultProbe->mRadius = 4096.f;
        mDefaultProbe->mProbeIndex = 0;
        LLReflectionMapManager::touchDefaultProbe(mDefaultProbe);
    }
}

void LLHeroProbeManager::cleanup()
{
    if (mPlanarTexture != 0)
    {
        LLImageGL::deleteTextures(1, &mPlanarTexture);
        mPlanarTexture = 0;
    }
    mPlanarWidth = 0;
    mPlanarHeight = 0;
    mPlanarValid = false;

    mTexture = nullptr;

    mProbes.clear();

    mDefaultProbe = nullptr;
}

void LLHeroProbeManager::doOcclusion()
{
    if (mDefaultProbe.notNull())
    {
        mDefaultProbe->mOccluded = false;
    }
}

void LLHeroProbeManager::reset()
{
    mReset = true;
}

bool LLHeroProbeManager::registerViewerObject(LLVOVolume* drawablep)
{
    llassert(drawablep != nullptr);

    if (std::find(mHeroVOList.begin(), mHeroVOList.end(), drawablep) == mHeroVOList.end())
    {
        // Probe isn't in our list for consideration.  Add it.
        mHeroVOList.push_back(drawablep);
        return true;
    }

    return false;
}

void LLHeroProbeManager::unregisterViewerObject(LLVOVolume* drawablep)
{
    std::vector<LLPointer<LLVOVolume>>::iterator found_itr = std::find(mHeroVOList.begin(), mHeroVOList.end(), drawablep);
    if (found_itr != mHeroVOList.end())
    {
        mHeroVOList.erase(found_itr);
    }
    // <FS:Beq> FIRE-34587 - Bugsplat crash in getIsDynamic due to lifetime management of hero probe and underlying objects
    // If the unregistered object is mNearestHero, reset mNearestHero and mDefaultProbe->mViewerObject
    if (drawablep == mNearestHero)
    {
        mNearestHero = nullptr;
        if (mDefaultProbe.notNull())
        {
            mDefaultProbe->mViewerObject = nullptr;
        }
    }
    // </FS:Beq>

}
