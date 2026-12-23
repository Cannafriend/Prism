/**
 * @file llviewerdisplay.cpp
 * @brief LLViewerDisplay class implementation
 *
 * $LicenseInfo:firstyear=2004&license=viewerlgpl$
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

#include "llviewerdisplay.h"

#include "fsyspath.h"
#include "hexdump.h"
#include "llagent.h"
#include "llagentcamera.h"
#include "llappviewer.h"
#include "llcoord.h"
#include "llcriticaldamp.h"
#include "llcubemap.h"
#include "lldir.h"
#include "lldrawpoolalpha.h"
#include "lldrawpoolbump.h"
#include "lldrawpoolwater.h"
#include "lldynamictexture.h"
#include "llenvironment.h"
#include "llfasttimer.h"
#include "llfeaturemanager.h"
#include "llfloatertools.h"
#include "llfocusmgr.h"
#include "llgl.h"
#include "llglheaders.h"
#include "llgltfmateriallist.h"
#include "llhudmanager.h"
#include "llimagepng.h"
#include "lllocalcliprect.h"
#include "llmachineid.h"
#include "llmemory.h"
#include "llparcel.h"
#include "llperfstats.h"
#include "llrender.h"
#include "prismframetracker.h"
#include "llscenemonitor.h"
#include "llsdjson.h"
#include "llselectmgr.h"
#include "llsky.h"
#include "llspatialpartition.h"
#include "lltexturefetch.h"
#include "llmeshrepository.h"
#include "llstartup.h"
#include "lltooldraganddrop.h"
#include "lltoolfocus.h"
#include "lltoolmgr.h"
#include "lltoolpie.h"
#include "lltracker.h"
#include "lltrans.h"
#include "llui.h"
#include "lluuid.h"
#include "llversioninfo.h"
#include "llviewercamera.h"
#include "llviewercontrol.h"
#include "llviewernetwork.h"
#include "llviewerobjectlist.h"
#include "llviewerparcelmgr.h"
#include "llviewerregion.h"
#include "llviewershadermgr.h"
#include "llviewertexturelist.h"
#include "llviewerwindow.h"
#include "llprismautohide.h"
#include "llvoavatarself.h"
#include "llvograss.h"
#include "llworld.h"
#include "pipeline.h"

#include <boost/json.hpp>
// [RLVa:KB] - Checked: 2011-05-22 (RLVa-1.3.1a)
#include "llvisualeffect.h"
#include "rlvactions.h"
#include "rlvlocks.h"
// [/RLVa:KB]
#include "llpresetsmanager.h"
#include "fsdata.h"

// <FS:PP> Render chat range spheres in 3D world
#include "lfsimfeaturehandler.h"
#include "llrendersphere.h"
#include "lluicolortable.h"
// </FS:PP>

#include <filesystem>
#include <iomanip>
#include <sstream>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

extern LLPointer<LLViewerTexture> gStartTexture;
extern bool gShiftFrame;

LLPointer<LLViewerTexture> gDisconnectedImagep = nullptr;

// used to toggle renderer back on after teleport
bool         gTeleportDisplay = false;
LLFrameTimer gTeleportDisplayTimer;
LLFrameTimer gTeleportArrivalTimer;
constexpr F32 RESTORE_GL_TIME = 5.f;  // Wait this long while reloading textures before we raise the curtain
// <FS:Ansariel> Draw Distance stepping; originally based on SpeedRez by Henri Beauchamp, licensed under LGPL
F32         gSavedDrawDistance = 0.0f;
F32         gLastDrawDistanceStep = 0.0f;
// <FS:Ansariel> FIRE-12004: Attachments getting lost on TP
LLFrameTimer gPostTeleportFinishKillObjectDelayTimer;

bool gForceRenderLandFence = false;
bool gDisplaySwapBuffers = false;
bool gDepthDirty = false;
bool gResizeScreenTexture = false;
bool gResizeShadowTexture = false;
bool gWindowResized = false;
bool gSnapshot = false;
bool gCubeSnapshot = false;
bool gSnapshotNoPost = false;
bool gShaderProfileFrame = false;

// This is how long the sim will try to teleport you before giving up.
constexpr F32 TELEPORT_EXPIRY = 15.0f;
// Additional time (in seconds) to wait per attachment
constexpr F32 TELEPORT_EXPIRY_PER_ATTACHMENT = 3.f;

U32 gRecentFrameCount = 0; // number of 'recent' frames
LLFrameTimer gRecentFPSTime;
LLFrameTimer gRecentMemoryTime;
LLFrameTimer gAssetStorageLogTime;

// Rendering stuff
void render_ui(F32 zoom_factor = 1.f, int subfield = 0);
void swap();
void render_hud_attachments();
void render_ui_3d();
void render_ui_2d();
void render_disconnected_background();

void getProfileStatsContext(boost::json::object& stats);
std::string getProfileStatsFilename();

void display_startup()
{
    if (   !gViewerWindow
        || !gViewerWindow->getActive()
        || !gViewerWindow->getWindow()->getVisible()
        || gViewerWindow->getWindow()->getMinimized()
        || gNonInteractive)
    {
        return;
    }

    gPipeline.updateGL();

    // Written as branch to appease GCC which doesn't like different
    // pointer types across ternary ops
    //
    if (!LLViewerFetchedTexture::sWhiteImagep.isNull())
    {
    LLTexUnit::sWhiteTexture = LLViewerFetchedTexture::sWhiteImagep->getTexName();
    }

    LLGLSDefault gls_default;

    // Required for HTML update in login screen
    static S32 frame_count = 0;

    LLGLState::checkStates();

    if (frame_count++ > 1) // make sure we have rendered a frame first
    {
        LLViewerDynamicTexture::updateAllInstances();
    }
    else
    {
        LL_DEBUGS("Window") << "First display_startup frame" << LL_ENDL;
    }

    LLGLState::checkStates();

    LLRenderTarget::ensureBackbufferBound();
    glClear(GL_DEPTH_BUFFER_BIT | GL_COLOR_BUFFER_BIT); // | GL_STENCIL_BUFFER_BIT);
    LLGLSUIDefault gls_ui;
    gPipeline.disableLights();

    if (gViewerWindow)
    gViewerWindow->setup2DRender();
    if (gViewerWindow)
    gViewerWindow->draw();
    gGL.flush();

    LLVertexBuffer::unbind();

    LLGLState::checkStates();

    if (gViewerWindow && gViewerWindow->getWindow())
    gViewerWindow->getWindow()->swapBuffers();

    glClear(GL_DEPTH_BUFFER_BIT);
}

void display_update_camera()
{
    LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Update Camera");
    // TODO: cut draw distance down if customizing avatar?
    // TODO: cut draw distance on per-parcel basis?

    // Cut draw distance in half when customizing avatar,
    // but on the viewer only.
    F32 final_far = gAgentCamera.mDrawDistance;
    // <FS:TJ> [FIRE-35748] Only enable the LL Draw Distance VRAM optimization when the setting is enabled
    static LLCachedControl<bool> use_vram_optimization(gSavedSettings, "FSDrawDistanceVRAMOptimization", false);
    // </FS:TJ>
    if (gCubeSnapshot)
    {
        static LLCachedControl<F32> reflection_probe_draw_distance(gSavedSettings, "RenderReflectionProbeDrawDistance", 64.f);
        final_far = reflection_probe_draw_distance();
    }
    else if (CAMERA_MODE_CUSTOMIZE_AVATAR == gAgentCamera.getCameraMode())
    {
        final_far *= 0.5f;
    }
    // When system memory is critically low or recovering, shrink draw distance.
    // <FS:TJ> [FIRE-35748] Only enable the LL Draw Distance VRAM optimization when the setting is enabled
    //else if (const F32 mem_factor = LLMemory::getSystemMemoryBudgetFactor(); mem_factor > 1.f)
    else if (const F32 mem_factor = LLMemory::getSystemMemoryBudgetFactor(); use_vram_optimization && mem_factor > 1.f)
    {
        final_far = llmax(32.f, final_far / mem_factor);
    }
// <FS:CR> Aurora sim
    if (LLWorld::getInstance()->getLockedDrawDistance())
    {
        //Reset the draw distance and do not update with the new val
        final_far = LLViewerCamera::getInstance()->getFar();
    }
// </FS:CR> Aurora sim
    LLViewerCamera::getInstance()->setFar(final_far);
    LLVOAvatar::sRenderDistance = llclamp(final_far, 16.f, 256.f);
    gViewerWindow->setup3DRender();

    if (!gCubeSnapshot)
    {
        // Update land visibility too
        LLWorld::getInstance()->setLandFarClip(final_far);
    }
}

// Write some stats to LL_INFOS()
namespace
{
    // 0 = steady state, 1 = visible world fast-rez (smooth FPS), 2 = teleport overlay hidden (full burst)
    int get_asset_load_stage()
    {
        static const LLViewerRegion* sLastRegion = nullptr;
        static LLFrameTimer sBurstTimer;
        static bool sTimerInitialized = false;

        const LLViewerRegion* cur_region = gAgent.getRegion();
        if (gTeleportDisplay || gAgent.getTeleportState() == LLAgent::TELEPORT_ARRIVING)
        {
            sLastRegion = cur_region;
            sBurstTimer.reset();
            sTimerInitialized = true;
            return 2;
        }
        if (!sTimerInitialized || cur_region != sLastRegion)
        {
            sLastRegion = cur_region;
            sBurstTimer.reset();
            sTimerInitialized = true;
            return 1;
        }
        if (sBurstTimer.getElapsedTimeF32() < 15.f)
        {
            return 1;
        }
        if (LLMeshRepository::sLODPending > 32)
        {
            return 1;
        }
        LLTextureFetch* fetcher = LLAppViewer::getTextureFetch();
        if (fetcher && fetcher->getNumRequests() > 128)
        {
            return 1;
        }
        return 0;
    }
}

void display_stats()
{
    LL_PROFILE_ZONE_SCOPED;
    constexpr F32 FPS_LOG_FREQUENCY = 10.f;
    if (gRecentFPSTime.getElapsedTimeF32() >= FPS_LOG_FREQUENCY)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("DS - FPS");
        LLTrace::Recording& recording = LLTrace::get_frame_recording().getLastRecording();
        F64 normalized_session_jitter = recording.getLastValue(LLStatViewer::NOTRMALIZED_FRAMETIME_JITTER_SESSION);
        F64 normalized_period_jitter = recording.getLastValue(LLStatViewer::NORMALIZED_FRAMTIME_JITTER_PERIOD);
        F32 fps = gRecentFrameCount / FPS_LOG_FREQUENCY;
        LL_INFOS() << llformat("FPS: %.02f SESSION JITTER: %.4f PERIOD JITTER: %.4f", fps, normalized_session_jitter, normalized_period_jitter) << LL_ENDL;
        gRecentFrameCount = 0;
        gRecentFPSTime.reset();
    }
    static LLCachedControl<F32> mem_log_freq(gSavedSettings, "MemoryLogFrequency", 600.f);
    if (mem_log_freq > 0.f && gRecentMemoryTime.getElapsedTimeF32() >= mem_log_freq)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("DS - Memory");
        gMemoryAllocated = U64Bytes(LLMemory::getCurrentRSS());
        U32Megabytes memory = gMemoryAllocated;
        LL_INFOS() << "MEMORY: " << memory << LL_ENDL;
        LLMemory::logMemoryInfo(true) ;
        gRecentMemoryTime.reset();
    }
    constexpr F32 ASSET_STORAGE_LOG_FREQUENCY = 60.f;
    if (gAssetStorageLogTime.getElapsedTimeF32() >= ASSET_STORAGE_LOG_FREQUENCY)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("DS - Asset Storage");
        gAssetStorageLogTime.reset();
        gAssetStorage->logAssetStorageInfo();
    }
}

namespace
{
    F32 check_teleport_timeout_and_percent(bool minimized)
    {
        S32 attach_count = 0;
        if (isAgentAvatarValid())
        {
            attach_count = gAgentAvatarp->getAttachmentCount();
        }
        const F32 teleport_save_time = TELEPORT_EXPIRY + TELEPORT_EXPIRY_PER_ATTACHMENT * attach_count;
        const F32 teleport_elapsed = gTeleportDisplayTimer.getElapsedTimeF32();
        const F32 teleport_percent = teleport_elapsed * (100.f / teleport_save_time);
        if (gAgent.getTeleportState() != LLAgent::TELEPORT_START && teleport_percent > 100.f)
        {
            // Give up. Don't keep the UI locked forever.
            LL_WARNS("Teleport") << "Giving up on teleport. elapsed time " << teleport_elapsed << " exceeds max time " << teleport_save_time << LL_ENDL;
            gAgent.setTeleportState(LLAgent::TELEPORT_NONE);
            gAgent.setTeleportMessage(std::string());
        }

        // Make sure the TP progress panel gets hidden in case the viewer window
        // is minimized *during* a TP. HB
        if (minimized)
        {
            gViewerWindow->setShowProgress(false, false);
        }

        return teleport_percent;
    }

    void reset_mouselook_fov_for_teleport()
    {
        // Reset view angle if in mouselook. Fixes camera angle getting stuck on teleport. -Zi
        if (!gAgentCamera.cameraMouselook())
        {
            return;
        }

        static LLCachedControl<bool> reset_camera_on_tp(gSavedSettings, "FSResetCameraOnTP");
        static LLCachedControl<LLVector3> nacl_ml_fov_values(gSavedSettings, "_NACL_MLFovValues");

        LLViewerCamera::instance().setDefaultFOV(DEFAULT_FIELD_OF_VIEW);
        if (reset_camera_on_tp())
        {
            gSavedSettings.setF32("CameraAngle", LLViewerCamera::instance().getView()); // FS:LO Dont reset rightclick zoom when we teleport however. Fixes FIRE-6246.
        }
        // Reset the marker for "currently zooming" in the mouselook zoom settings. -Zi
        LLVector3 vTemp = nacl_ml_fov_values();
        vTemp.mV[VZ] = 0.0f;
        gSavedSettings.setVector3("_NACL_MLFovValues", vTemp);
    }

    void update_tp_progress_ui(
        bool minimized,
        bool show_progress,
        bool hide_cancel,
        F32 percent,
        const std::string* status,
        const std::string* motd = nullptr)
    {
        if (minimized)
        {
            return;
        }

        if (show_progress)
        {
            static LLCachedControl<bool> disable_teleport_screens(gSavedSettings, "FSDisableTeleportScreens");
            gViewerWindow->setShowProgress(true, !disable_teleport_screens());
        }
        if (hide_cancel)
        {
            gViewerWindow->setProgressCancelButtonVisible(false, LLTrans::getString("Cancel"));
        }
        gViewerWindow->setProgressPercent(percent);
        if (status)
        {
            gViewerWindow->setProgressString(*status);
        }
        if (motd)
        {
            gViewerWindow->setProgressMessage(*motd);
        }
    }

    void update_tp_display(bool minimized)
    {
        static LLCachedControl<F32> teleport_arrival_delay(gSavedSettings, "TeleportArrivalDelay");

        const F32 teleport_percent = check_teleport_timeout_and_percent(minimized);
        const std::string& message = gAgent.getTeleportMessage();

        switch (gAgent.getTeleportState())
        {
            case LLAgent::TELEPORT_PENDING:
            {
                gTeleportDisplayTimer.reset();
                const std::string& msg = LLAgent::sTeleportProgressMessages["pending"];
                update_tp_progress_ui(minimized, true, false, llmin(teleport_percent, 0.0f), &msg);
                gAgent.setTeleportMessage(msg);
                break;
            }

            case LLAgent::TELEPORT_START:
            {
                // Transition to REQUESTED. Viewer has sent some kind
                // of TeleportRequest to the source simulator
                reset_mouselook_fov_for_teleport();

                gTeleportDisplayTimer.reset();
                const std::string& msg = LLAgent::sTeleportProgressMessages["requesting"];
                LL_INFOS("Teleport") << "A teleport request has been sent, setting state to TELEPORT_REQUESTED" << LL_ENDL;
                gAgent.setTeleportState(LLAgent::TELEPORT_REQUESTED);
                gAgent.setTeleportMessage(msg);
                FSData::instance().selectNextMOTD();
                update_tp_progress_ui(minimized, true, false, llmin(teleport_percent, 0.0f), &msg, &gAgent.mMOTD);
                break;
            }

            case LLAgent::TELEPORT_REQUESTED:
                // Waiting for source simulator to respond
                update_tp_progress_ui(minimized, false, false, llmin(teleport_percent, 37.5f), &message);
                break;

            case LLAgent::TELEPORT_MOVING:
                // Viewer has received destination location from source simulator
                update_tp_progress_ui(minimized, false, false, llmin(teleport_percent, 75.f), &message);
                break;

            case LLAgent::TELEPORT_START_ARRIVAL:
                // Transition to ARRIVING. Viewer has received avatar update, etc.,
                // from destination simulator
                gTeleportArrivalTimer.reset();
                LL_INFOS("Teleport") << "Changing state to TELEPORT_ARRIVING" << LL_ENDL;
                gAgent.setTeleportState(LLAgent::TELEPORT_ARRIVING);
                gAgent.setTeleportMessage(LLAgent::sTeleportProgressMessages["arriving"]);
                gAgent.sheduleTeleportIM();
                gTextureList.mForceResetTextureStats = true;
                LLVertexBuffer::trimMegaArena();
                gAgentCamera.resetView(true, true);
                update_tp_progress_ui(minimized, false, true, 75.f, nullptr);

                // <FS:Ansariel> FIRE-12004: Attachments getting lost on TP
                gPostTeleportFinishKillObjectDelayTimer.reset();
                break;

            case LLAgent::TELEPORT_ARRIVING:
            // Make the user wait while content "pre-caches"
            {
                const F32 delay = teleport_arrival_delay();
                F32 arrival_fraction = (delay > 0.f) ? (gTeleportArrivalTimer.getElapsedTimeF32() / delay) : 2.f;
                if (arrival_fraction > 1.f)
                {
                    arrival_fraction = 1.f;
                    LL_INFOS("Teleport") << "arrival_fraction is " << arrival_fraction << " changing state to TELEPORT_NONE" << LL_ENDL;
                    gAgent.setTeleportState(LLAgent::TELEPORT_NONE);
                }
                update_tp_progress_ui(minimized, false, true, arrival_fraction * 25.f + 75.f, &message);
                break;
            }

            case LLAgent::TELEPORT_LOCAL:
                // Same-sim teleport completes immediately without local delay (FIRE-8721).
                LL_INFOS("Teleport") << "State is local (elapsed " << gTeleportDisplayTimer.getElapsedTimeF32()
                                     << "s); setting state to TELEPORT_NONE"
                                     << LL_ENDL;
                gAgent.setTeleportState(LLAgent::TELEPORT_NONE);
                break;

            case LLAgent::TELEPORT_NONE:
                // No teleport in progress
                gViewerWindow->setShowProgress(false, false);
                gTeleportDisplay = false;
                break;
        }
    }

    void update_images_and_materials(bool throttle_periodic)
    {
        LL_PROFILE_ZONE_NAMED("Update Images");

        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Class");
            LLViewerTexture::updateClass();
        }

        if (!throttle_periodic || (gFrameCount & 3u) == 0u)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Image Update Bump");
            gBumpImageList.updateImages(); // must be called before gTextureList version so that its textures are thrown out first.
        }

        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("List");
            const int stage = get_asset_load_stage();
            F32 max_image_decode_time;
            if (stage == 2)
            {
                max_image_decode_time = llclamp(0.250f * gFrameIntervalSeconds.value(), 0.010f, 0.016f);
            }
            else if (stage == 1)
            {
                max_image_decode_time = llclamp(0.120f * gFrameIntervalSeconds.value(), 0.004f, 0.007f);
            }
            else
            {
                max_image_decode_time = llclamp(0.050f * gFrameIntervalSeconds.value(), 0.0005f, 0.0015f);
            }
            gTextureList.updateImages(max_image_decode_time);
        }

        if (!throttle_periodic || (gFrameCount & 7u) == 0u)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("GLTF Materials Cleanup");
            // remove dead gltf materials
            gGLTFMaterialList.flushMaterials();
        }
    }

    void disable_hud_render_types()
    {
        if (gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_HUD))
        { // don't draw hud objects in this frame
            gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_HUD);
        }

        if (gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_HUD_PARTICLES))
        { // don't draw hud particles in this frame
            gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_HUD_PARTICLES);
        }
    }

    void clear_deferred_screen_target()
    {
        gGL.setColorMask(true, true);

        gPipeline.mRT->deferredScreen.bindTarget();
        if (gUseWireframe)
        {
            constexpr F32 g = 0.5f;
            glClearColor(g, g, g, 1.f);
        }
        else
        {
            glClearColor(0.f, 0.f, 0.f, 0.f);
        }
        gPipeline.mRT->deferredScreen.clear();
    }

    bool handle_window_resize()
    {
        if (gWindowResized)
        { // skip render on frames where window has been resized
            LL_DEBUGS("Window") << "Resizing window" << LL_ENDL;
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Resize Window");
            gGL.flush();
            LLRenderTarget::ensureBackbufferBound();
            glClear(GL_COLOR_BUFFER_BIT);
            gViewerWindow->getWindow()->swapBuffers();
            LLPipeline::refreshCachedSettings();
            gPipeline.resizeScreenTexture();
            gResizeScreenTexture = false;
            gWindowResized = false;
            return true;
        }

        if (gResizeShadowTexture)
        { // skip render on frames where window has been resized
            gPipeline.resizeShadowTexture();
            // gResizeShadowTexture = false; // <FS:Beq/> This prevents the deferred resize from working properly.
        }

        return false;
    }

    bool handle_inactive_or_minimized_frame(bool rebuild)
    {
        // Don't draw if the window is hidden or minimized.
        // In fact, must explicitly check the minimized state before drawing.
        // Attempting to draw into a minimized window causes a GL error. JC
        if (   gViewerWindow->getActive()
            && gViewerWindow->getWindow()->getVisible()
            && !gViewerWindow->getWindow()->getMinimized()
            && !gNonInteractive)
        {
            return false;
        }

        // Clean up memory the pools may have allocated
        if (rebuild)
        {
            stop_glerror();
            gPipeline.rebuildPools();
            stop_glerror();
        }

        // <FS:ND> FIRE-15789; Make sure there's not backlog for thousands and thousands of beam objects
        LLHUDObject::renderAllForTimer();
        // </FS:ND>

        stop_glerror();
        gViewerWindow->returnEmptyPicks();
        stop_glerror();

        // We still need to update the teleport progress (to get changes done
        // in TP states, else the sim does not get the messages signaling the
        // agent's arrival). This fixes BUG-230616. HB
        if (gTeleportDisplay)
        {
            // true = minimized, do not show/update the TP screen. HB
            update_tp_display(true);
        }

        // Run texture subsystem to discard memory while backgrounded
        if (!gNonInteractive)
        {
            update_images_and_materials(false);
        }
        return true;
    }

    void reset_draw_distance_stepping()
    {
        LLPresetsManager::instance().setIsDrawDistanceSteppingActive(false);
        gSavedDrawDistance = 0.0f;
        gLastDrawDistanceStep = 0.0f;
        gSavedSettings.setF32("FSSavedRenderFarClip", 0.0f);
    }

    void update_draw_distance_stepping()
    {
        // <FS::Ansariel> Draw Distance stepping; originally based on SpeedRez by Henri Beauchamp, licensed under LGPL
        // Progressively increase draw distance after TP when required.
        static LLCachedControl<F32> renderFarClip(gSavedSettings, "RenderFarClip");
        if (gSavedDrawDistance <= 0.0f || gAgent.getTeleportState() != LLAgent::TELEPORT_NONE)
        {
            return;
        }

        if (gLastDrawDistanceStep != renderFarClip())
        {
            reset_draw_distance_stepping();
            return;
        }

        if (gTeleportArrivalTimer.getElapsedTimeF32() >=
            static_cast<F32>(gSavedSettings.getU32("FSRenderFarClipSteppingInterval")))
        {
            gTeleportArrivalTimer.reset();
            F32 current = gSavedSettings.getF32("RenderFarClip");
            if (gSavedDrawDistance > current)
            {
                current *= 2.0f;
                if (current > gSavedDrawDistance)
                {
                    current = gSavedDrawDistance;
                }
                gSavedSettings.setF32("RenderFarClip", current);
                gLastDrawDistanceStep = current;
            }
            if (current >= gSavedDrawDistance)
            {
                reset_draw_distance_stepping();
            }
        }
        // </FS::Ansariel>
    }

    void update_progress_and_draw_distance_stepping()
    {
        if (gTeleportDisplay)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Teleport Display");
            LLAppViewer::instance()->pingMainloopTimeout("Display:Teleport");
            // Note: false = not minimized, do update the TP screen. HB
            update_tp_display(false);
        }
        else if (LLAppViewer::instance()->logoutRequestSent())
        {
            LLAppViewer::instance()->pingMainloopTimeout("Display:Logout");
            F32 percent_done = gLogoutTimer.getElapsedTimeF32() * 100.f / gLogoutMaxTime;
            if (percent_done > 100.f)
            {
                percent_done = 100.f;
            }

            if (LLApp::isExiting())
            {
                percent_done = 100.f;
            }

            gViewerWindow->setProgressPercent(percent_done);
            gViewerWindow->setProgressMessage(std::string());
        }
        else if (gRestoreGL)
        {
            LLAppViewer::instance()->pingMainloopTimeout("Display:RestoreGL");
            F32 percent_done = gRestoreGLTimer.getElapsedTimeF32() * 100.f / RESTORE_GL_TIME;
            if (percent_done > 100.f)
            {
                gViewerWindow->setShowProgress(false, false);
                gRestoreGL = false;
            }
            else
            {
                if (LLApp::isExiting())
                {
                    percent_done = 100.f;
                }

                gViewerWindow->setProgressPercent(percent_done);
            }
            gViewerWindow->setProgressMessage(std::string());
        }

        update_draw_distance_stepping();
    }

    void update_dynamic_textures()
    {
        if (!gPipeline.hasRenderDebugFeatureMask(LLPipeline::RENDER_DEBUG_FEATURE_DYNAMIC_TEXTURES))
        {
            return;
        }

        LLAppViewer::instance()->pingMainloopTimeout("Display:DynamicTextures");
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Update Dynamic Textures");
        if (LLViewerDynamicTexture::updateAllInstances())
        {
            gGL.setColorMask(true, true);
            LLRenderTarget::ensureBackbufferBound();
            glClear(GL_DEPTH_BUFFER_BIT);
        }
    }

    F32 compute_geom_update_budget()
    {
        const int stage = get_asset_load_stage();
        if (stage == 2)
        {
            return llclamp(0.200f * gFrameIntervalSeconds.value(), 0.006f, 0.012f);
        }
        if (stage == 1)
        {
            return llclamp(0.100f * gFrameIntervalSeconds.value(), 0.002f, 0.004f);
        }
        return llmax(0.002f, 0.005f * 10.f * gFrameIntervalSeconds.value());
    }

    void collect_group_preskin_tasks(
        LLVOAvatar* av,
        LLSpatialGroup* grp,
        std::vector<LLVertexBuffer::PreSkinTask>& tasks,
        U32& total_verts)
    {
        for (const auto& kv : grp->mDrawMap)
        {
            for (const LLPointer<LLDrawInfo>& info_ptr : kv.second)
            {
                LLDrawInfo* info = info_ptr.get();
                if (!info || !info->mVertexBuffer || !info->mSkinInfo || info->mModelMatrix != nullptr)
                {
                    continue;
                }
                LLVertexBuffer* vb = info->mVertexBuffer.get();
                if (!vb->isRiggedMegaArena() || vb->isPreSkinnedThisFrame(gFrameCount))
                {
                    continue;
                }
                const U32 nverts = static_cast<U32>(vb->getNumVerts());
                if (nverts == 0u)
                {
                    continue;
                }
                const LLVOAvatar::MatrixPaletteCache& mpc = av->updateSkinInfoMatrixPalette(info->mSkinInfo);
                if (mpc.mJointCount == 0 || mpc.mUboOffset == 0xFFFFFFFFu)
                {
                    continue;
                }
                if (vb->isMapped())
                {
                    vb->unmapBuffer();
                }
                vb->setPreSkinnedFrame(gFrameCount);
                tasks.push_back({
                    static_cast<U32>(vb->getMegaBaseVertex()),
                    nverts,
                    LLVOAvatar::getBoneBaseInstance(mpc),
                    total_verts
                });
                total_verts += nverts;
            }
        }
    }

    void collect_bridge_preskin_tasks(
        LLVOAvatar* av,
        LLSpatialBridge* bridge,
        std::vector<LLVertexBuffer::PreSkinTask>& tasks,
        U32& total_verts)
    {
        if (!bridge || bridge->isDead() || !bridge->mOctree)
        {
            return;
        }
        using BridgeOctreeNode = std::remove_pointer_t<decltype(bridge->mOctree)>;
        const BridgeOctreeNode* stack[64];
        int sp = 0;
        stack[sp++] = bridge->mOctree;
        while (sp > 0)
        {
            const BridgeOctreeNode* node = stack[--sp];
            LLSpatialGroup* grp = static_cast<LLSpatialGroup*>(node->getListener(0));
            if (grp && !grp->isDead())
            {
                collect_group_preskin_tasks(av, grp, tasks, total_verts);
            }
            const S32 child_count = node->getChildCount();
            for (S32 ci = 0; ci < child_count && sp < 64; ++ci)
            {
                stack[sp++] = node->getChild(ci);
            }
        }
    }

    static U32 sLastPreSkinTaskCount = 0u;

    void dispatch_rigged_compute_preskinning()
    {
        sLastPreSkinTaskCount = 0u;
        // GPU Compute Pre-Skinning (1x per frame for all active MEGA_RIGGED avatar meshes).
        // Eliminates redundant vertex skinning across Shadow C0/C1/Spot, PreZ, GBuf, and AlphaPostW.
        static LLCachedControl<bool> enable_preskin(gSavedSettings, "RenderComputePreSkinning", false);
        if (!enable_preskin || !gGLManager.mHasRiggedSSBO || !LLVertexBuffer::isRiggedPreSkinSupported())
        {
            LLVertexBuffer::setRiggedPreSkinActive(false);
            return;
        }

        static std::vector<LLVertexBuffer::PreSkinTask> sPreSkinTasks;
        sPreSkinTasks.clear();
        U32 total_verts = 0u;
        static LLCachedControl<F32> max_av_load_dist(gSavedSettings, "RenderAvatarMaxLoadDistance", 0.f);
        const F32 max_d = max_av_load_dist();
        const F32 max_d_sq = max_d * max_d;
        const bool check_dist = (max_d > 0.f) && isAgentAvatarValid();
        const LLVector3 self_pos = check_dist ? gAgentAvatarp->getRenderPosition() : LLVector3::zero;

        for (LLCharacter* ch : LLCharacter::sInstances)
        {
            LLVOAvatar* av = static_cast<LLVOAvatar*>(ch);
            if (!av || av->isDead() || !av->isVisible() || !av->isFullyLoaded())
            {
                continue;
            }
            if (check_dist && !av->isSelf() && !av->isControlAvatar()
                && dist_vec_squared(av->getRenderPosition(), self_pos) > max_d_sq)
            {
                continue;
            }
            av->refreshFlatAttachmentBridges();
            for (const auto& bridge_drawable : av->mFlatAttachmentBridges)
            {
                collect_bridge_preskin_tasks(
                    av, static_cast<LLSpatialBridge*>(bridge_drawable.get()), sPreSkinTasks, total_verts);
            }
        }

        if (!sPreSkinTasks.empty() && total_verts > 0u)
        {
            LLVOAvatar::bindBoneSSBO();
            LLVertexBuffer::dispatchRiggedPreSkinning(
                sPreSkinTasks.data(), static_cast<U32>(sPreSkinTasks.size()), total_verts);
            sLastPreSkinTaskCount = static_cast<U32>(sPreSkinTasks.size());
        }
        else
        {
            LLVertexBuffer::setRiggedPreSkinActive(false);
        }
    }

    void update_sun_shadow_and_impostors(LLViewerCamera& camera)
    {
        if (gFrameCount > 1)
        {
            gPipeline.generateSunShadow(camera);
        }

        LLVertexBuffer::unbind();
        LLGLState::checkStates();

        glm::mat4 proj = get_current_projection();
        glm::mat4 mod = get_current_modelview();
        glViewport(0, 0, 512, 512);

        LLVOAvatar::updateImpostors();

        set_current_projection(proj);
        set_current_modelview(mod);
        gGL.matrixMode(LLRender::MM_PROJECTION);
        gGL.loadMatrix(glm::value_ptr(proj));
        gGL.matrixMode(LLRender::MM_MODELVIEW);
        gGL.loadMatrix(glm::value_ptr(mod));
        gViewerWindow->setup3DViewport();

        LLGLState::checkStates();
    }

    bool run_mega_depth_prepass()
    {
        static LLCachedControl<bool> render_mega_depth_prepass(gSavedSettings, "RenderMegaDepthPrePass", true);
        static LLCachedControl<bool> render_depth_pre_pass(gSavedSettings, "RenderDepthPrePass", false);
        auto* simple_pool = static_cast<LLRenderPass*>(gPipeline.getPool(LLDrawPool::POOL_SIMPLE));
        if (gUseWireframe || (!render_mega_depth_prepass && !render_depth_pre_pass) || !simple_pool)
        {
            return false;
        }

        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Mega Depth Pre-Pass");
        LLGLEnable prepass_cull(GL_CULL_FACE);
        LLGLDepthTest prepass_depth(GL_TRUE, GL_TRUE, GL_LESS);
        gGL.setColorMask(false, false);
        gGLLastMatrix = nullptr;
        gGL.matrixMode(LLRender::MM_MODELVIEW);
        gGL.loadMatrix(gGLModelView);

        static constexpr U32 sStaticOpaquePrePassTypes[] = {
            LLRenderPass::PASS_SIMPLE,
            LLRenderPass::PASS_FULLBRIGHT,
            LLRenderPass::PASS_SHINY,
            LLRenderPass::PASS_FULLBRIGHT_SHINY,
            LLRenderPass::PASS_BUMP,
            LLRenderPass::PASS_MATERIAL,
            LLRenderPass::PASS_MATERIAL_ALPHA_EMISSIVE,
            LLRenderPass::PASS_SPECMAP,
            LLRenderPass::PASS_SPECMAP_EMISSIVE,
            LLRenderPass::PASS_NORMMAP,
            LLRenderPass::PASS_NORMMAP_EMISSIVE,
            LLRenderPass::PASS_NORMSPEC,
            LLRenderPass::PASS_NORMSPEC_EMISSIVE
        };

        gOcclusionProgram.bind();
        simple_pool->pushUntexturedBatchesMulti(
            sStaticOpaquePrePassTypes, LL_ARRAY_SIZE(sStaticOpaquePrePassTypes), false);
        simple_pool->pushUntexturedGLTFBatches(LLRenderPass::PASS_GLTF_PBR);

        if (gOcclusionProgram.mRiggedVariant && LLVertexBuffer::isRiggedPreSkinActive())
        {
            gOcclusionProgram.bind(true);
            // pushUntexturedBatchesMulti(..., rigged=true) internally adds +1 to map each base PASS_* to PASS_*_RIGGED.
            simple_pool->pushUntexturedBatchesMulti(
                sStaticOpaquePrePassTypes, LL_ARRAY_SIZE(sStaticOpaquePrePassTypes), true);
            simple_pool->pushUntexturedRiggedGLTFBatches(LLRenderPass::PASS_GLTF_PBR_RIGGED);
        }

        gOcclusionProgram.unbind();
        LLVertexBuffer::unbind();
        gGLLastMatrix = nullptr;
        gGL.loadMatrix(gGLModelView);
        return true;
    }

    void unbind_all_texture_units()
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Texture Unbind");
        gGL.flush();
        for (S32 i = 0; i < gGLManager.mNumTextureImageUnits; i++)
        { // dummy cleanup of any currently bound textures
            LLTexUnit* unit = gGL.getTexUnit(i);
            if (unit->getCurrType() != LLTexUnit::TT_NONE)
            {
                unit->disableFast();
            }
        }
    }

    void render_world_scene(LLViewerCamera& camera, bool rebuild, bool run_inline_passes)
    {
        // Render mirrors and associated hero probes before we render the rest of the scene.
        // This ensures the scene state in the hero probes are exactly the same as the rest of the scene before we render it.
        if (gPipeline.RenderMirrors && !gSnapshot)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Update hero probes");
            LL_PROFILE_GPU_ZONE("hero manager")
            gPipeline.mHeroProbeManager.update();
            gPipeline.mHeroProbeManager.renderProbes();
        }

        static LLCachedControl<bool> prism_frame_csv(gSavedSettings, "PrismFrameTelemetryCSV", false);
        PrismFrameTracker::instance().beginFrame(prism_frame_csv());

        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("display - 1");
        LLAppViewer::instance()->pingMainloopTimeout("Display:Update");
        disable_hud_render_types();

        stop_glerror();
        display_update_camera();
        stop_glerror();

        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Env Update");
            // update all the sky/atmospheric/water settings
            LLEnvironment::instance().update(&camera);
        }

        // *TODO: merge these two methods
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("HUD Update");
            LLHUDManager::getInstance()->updateEffects();
            LLHUDObject::updateAll();
            stop_glerror();
        }

        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Update Geom");
            const F32 max_geom_update_time = compute_geom_update_budget();
            gPipeline.createObjects(max_geom_update_time);
            gPipeline.processPartitionQ();
            gPipeline.updateGeom(max_geom_update_time);
            stop_glerror();
        }

        gPipeline.updateGL();
        stop_glerror();

        LLAppViewer::instance()->pingMainloopTimeout("Display:Cull");

        // Increment drawable frame counter
        LLDrawable::incrementVisible();

        LLSpatialGroup::sNoDelete = true;
        LLTexUnit::sWhiteTexture = LLViewerFetchedTexture::sWhiteImagep->getTexName();

        const S32 occlusion = LLPipeline::sUseOcclusion;
        if (gDepthDirty)
        { // depth buffer is invalid, don't overwrite occlusion state
            LLPipeline::sUseOcclusion = llmin(occlusion, 1);
        }
        gDepthDirty = false;

        LLGLState::checkStates();

        static LLCullResult result;
        LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;
        LLPipeline::sUnderWaterRender = camera.cameraUnderWater();
        gPipeline.updateCull(camera, result);
        stop_glerror();

        LLGLState::checkStates();

        LLAppViewer::instance()->pingMainloopTimeout("Display:Swap");

        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("display - 2")
            if (gResizeScreenTexture)
            {
                gPipeline.resizeScreenTexture();
                gResizeScreenTexture = false;
            }

            gGL.setColorMask(true, true);
            glClearColor(0.f, 0.f, 0.f, 0.f);

            LLGLState::checkStates();

            PrismFrameTracker::instance().beginStage(PrismFrameTracker::STAGE_PRESKIN);
            dispatch_rigged_compute_preskinning();
            PrismFrameTracker::instance().endStage(PrismFrameTracker::STAGE_PRESKIN);

            if (run_inline_passes)
            {
                update_sun_shadow_and_impostors(camera);
            }
            LLRenderTarget::ensureBackbufferBound();
            glClear(GL_DEPTH_BUFFER_BIT);
        }

        // Update images, using the image stats generated during object update/culling.
        // Doing this here gives hardware occlusion queries extra time to complete.
        LLAppViewer::instance()->pingMainloopTimeout("Display:UpdateImages");
        update_images_and_materials(true);

        LLGLState::checkStates();

        // StateSort: take visible objects and add them to the appropriate draw orders.
        LLAppViewer::instance()->pingMainloopTimeout("Display:StateSort");
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("display - 4")
            LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;
            gPipeline.stateSort(camera, result);
            stop_glerror();

            if (rebuild)
            {
                gPipeline.rebuildPools();
                stop_glerror();
            }
        }

        LLSceneMonitor::getInstance()->fetchQueryResult();

        LLGLState::checkStates();

        LLPipeline::sUseOcclusion = occlusion;

        {
            LLAppViewer::instance()->pingMainloopTimeout("Display:Sky");
            LL_PROFILE_ZONE_NAMED_CATEGORY_ENVIRONMENT("update sky");
            gSky.updateSky();
        }

        if (gUseWireframe)
        {
            glClearColor(0.5f, 0.5f, 0.5f, 0.f);
            LLRenderTarget::ensureBackbufferBound();
            glClear(GL_COLOR_BUFFER_BIT);
        }

        LLAppViewer::instance()->pingMainloopTimeout("Display:RenderStart");

        LLPipeline::sUnderWaterRender = camera.cameraUnderWater();

        // <FS:CR> Aurora Sim
        if (!LLWorld::getInstance()->getAllowRenderWater())
        {
            LLPipeline::sUnderWaterRender = false;
        }
        // </FS:CR> Aurora Sim
        LLGLState::checkStates();

        stop_glerror();

        clear_deferred_screen_target();

        gGL.setColorMask(true, false);

        LLAppViewer::instance()->pingMainloopTimeout("Display:RenderGeom");

        if (!(LLAppViewer::instance()->logoutRequestSent() && LLAppViewer::instance()->hasSavedFinalSnapshot())
            && !gRestoreGL)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("display - 5")
            LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;

            PrismFrameTracker::instance().beginStage(PrismFrameTracker::STAGE_PREZ);
            (void)run_mega_depth_prepass();
            PrismFrameTracker::instance().endStage(PrismFrameTracker::STAGE_PREZ);

            gGL.setColorMask(true, true);
            {
                LLGLDepthTest gbuf_depth(GL_TRUE, GL_TRUE, GL_LEQUAL);
                PrismFrameTracker::instance().beginStage(PrismFrameTracker::STAGE_GBUF);
                gPipeline.renderGeomDeferred(camera, true);
                PrismFrameTracker::instance().endStage(PrismFrameTracker::STAGE_GBUF);
            }
        }

        unbind_all_texture_units();

        LLAppViewer::instance()->pingMainloopTimeout("Display:RenderFlush");

        LLRenderTarget& rt = (gPipeline.sRenderDeferred ? gPipeline.mRT->deferredScreen : gPipeline.mRT->screen);
        rt.flush();

        if (LLPipeline::sRenderDeferred)
        {
            PrismFrameTracker::instance().beginStage(PrismFrameTracker::STAGE_SSAO_SUN);
            gPipeline.renderDeferredLighting();
            PrismFrameTracker::instance().endStage(PrismFrameTracker::STAGE_SSAO_SUN);
        }

        LLPipeline::sUnderWaterRender = false;

        {
            // capture the frame buffer.
            LLSceneMonitor::getInstance()->capture();
        }

        LLAppViewer::instance()->pingMainloopTimeout("Display:RenderUI");
        if (run_inline_passes)
        {
            render_ui();
            swap();
        }

        LLSpatialGroup::sNoDelete = false;

        gPipeline.clearReferences();

        const U32 vram_mb = static_cast<U32>(
            (LLImageGL::getTextureBytesAllocated() + LLVertexBuffer::getBytesAllocated() + LLVertexBuffer::getArenaBytesAllocated()) >> 20);
        PrismFrameTracker::instance().endFrame(
            gFrameCount,
            static_cast<U32>(llmax(LLVOAvatar::sNumVisibleAvatars, 0)),
            sLastPreSkinTaskCount,
            vram_mb);
    }

    void dump_shader_profile_report()
    {
        gShaderProfileFrame = false;
        boost::json::value stats{ boost::json::object_kind };
        getProfileStatsContext(stats.as_object());
        LLGLSLShader::finishProfile(stats);

        auto report_name = getProfileStatsFilename();
        llofstream outf(report_name);
        if (!outf)
        {
            LL_WARNS() << "Couldn't write to " << std::quoted(report_name) << LL_ENDL;
        }
        else
        {
            outf << stats;
            LL_INFOS() << "(also dumped to " << std::quoted(report_name) << ")" << LL_ENDL;
        }
    }
}

// Paint the display!
void display(bool rebuild, F32 zoom_factor, int subfield, bool for_snapshot)
{
    LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Render");
    LL_PROFILE_GPU_ZONE("Render");

    LLPerfStats::RecordSceneTime T (LLPerfStats::StatType_t::RENDER_DISPLAY); // render time capture - This is the main stat for overall rendering.

    LLViewerCamera& camera = LLViewerCamera::instance();

    if (handle_window_resize())
    {
        return;
    }

    gSnapshot = for_snapshot;
    // Deferred snapshots still run sun shadow, impostors, and inline render_ui()/swap()
    // because LLViewerWindow::rawSnapshot() skips external render_ui()/swap() when
    // LLPipeline::sRenderDeferred is true and LLViewerWindow::simpleSnapshot() relies
    // on display() running renderFinalize() (both suppress buffer swaps via gDisplaySwapBuffers = false).
    const bool run_inline_passes = !for_snapshot || LLPipeline::sRenderDeferred;

    LLGLSDefault gls_default;
    LLGLDepthTest gls_depth(GL_TRUE, GL_TRUE, GL_LEQUAL);

    LLVertexBuffer::unbind();

    LLGLState::checkStates();

    gPipeline.disableLights();

    if (handle_inactive_or_minimized_frame(rebuild))
    {
        return;
    }

    gViewerWindow->checkSettings();

    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Picking");
        gViewerWindow->performPick();
    }

    LLAppViewer::instance()->pingMainloopTimeout("Display:CheckStates");
    LLGLState::checkStates();

    // Logic for forcing window updates if we're in drone mode.
    // *TODO: Investigate running display() during gHeadlessClient.  See if this early exit is needed DK 2011-02-18
    if (gHeadlessClient)
    {
#if LL_WINDOWS
        static F32 last_update_time = 0.f;
        if ((gFrameTimeSeconds - last_update_time) > 1.f)
        {
            InvalidateRect((HWND)gViewerWindow->getPlatformWindow(), nullptr, false);
            last_update_time = gFrameTimeSeconds;
        }
#elif LL_DARWIN
        // MBW -- Do something clever here.
#endif
        // Not actually rendering, don't bother.
        return;
    }

    // Bail out if we're in the startup state and don't want to try to render the world.
    if (LLStartUp::getStartupState() < STATE_STARTED)
    {
        LLAppViewer::instance()->pingMainloopTimeout("Display:Startup");
        display_startup();
        return;
    }

    if (gShaderProfileFrame)
    {
        LLGLSLShader::initProfile();
    }

    // Update GL Texture statistics
    LLAppViewer::instance()->pingMainloopTimeout("Display:TextureStats");
    stop_glerror();

    LLImageGL::updateStats(gFrameTimeSeconds);

    static LLCachedControl<S32> avatar_name_tag_mode(gSavedSettings, "AvatarNameTagMode", 1);
    static LLCachedControl<S32> name_tag_show_group_titles(gSavedSettings, "GroupTitlesTagMode", 2 /*all group tags*/);
    // <FS:CR> Aurora sim
    auto& world_instance = LLWorld::instance();
    LLVOAvatar::sRenderName = avatar_name_tag_mode > world_instance.getAllowRenderName() ? world_instance.getAllowRenderName() : avatar_name_tag_mode;
    LLVOAvatar::sRenderGroupTitles = LLVOAvatar::sRenderName > 0 ? name_tag_show_group_titles : 0;
    // </FS:CR> Aurora sim

    gPipeline.mBackfaceCull = true;
    gFrameCount++;
    gRecentFrameCount++;
    if (gFocusMgr.getAppHasFocus())
    {
        gForegroundFrameCount++;
    }

    update_progress_and_draw_distance_stepping();

    // Update the camera
    LLAppViewer::instance()->pingMainloopTimeout("Display:Camera");
    if (LLViewerCamera::instanceExists())
    {
        camera.setZoomParameters(zoom_factor, subfield);
        camera.setNear(MIN_NEAR_PLANE);
    }

    if (gDisconnected)
    {
        LLAppViewer::instance()->pingMainloopTimeout("Display:Disconnected");
        render_ui();
        swap();
    }
    else
    {
        LLAppViewer::instance()->pingMainloopTimeout("Display:RenderSetup");
        stop_glerror();

        // Slam lighting parameters back to our defaults.
        // Note that these are not the same as GL defaults...
        gGL.setAmbientLightColor(LLColor4::white);
        stop_glerror();

        update_dynamic_textures();

        gViewerWindow->setup3DViewport();

        gPipeline.resetFrameStats(); // Reset per-frame statistics.

        if (!LLApp::isExiting())
        {
            render_world_scene(camera, rebuild, run_inline_passes);
        }
    }

    LLAppViewer::instance()->pingMainloopTimeout("Display:FrameStats");

    stop_glerror();

    display_stats();

    LLAppViewer::instance()->pingMainloopTimeout("Display:Done");

    gShiftFrame = false;

    if (gShaderProfileFrame)
    {
        dump_shader_profile_report();
    }
}

void getProfileStatsContext(boost::json::object& stats)
{
    // populate the context with info from LLFloaterAbout
    auto contextit = stats.emplace("context",
                                   LlsdToJson(LLAppViewer::instance()->getViewerInfo())).first;
    auto& context = contextit->value().as_object();

    // then add a few more things
    unsigned char unique_id[MAC_ADDRESS_BYTES]{};
    LLMachineID::getUniqueID(unique_id, sizeof(unique_id));
    context.emplace("machine", stringize(LL::hexdump(unique_id, sizeof(unique_id))));
    context.emplace("grid", LLGridManager::instance().getGrid());
    LLViewerRegion* region = gAgent.getRegion();
    if (region)
    {
        context.emplace("regionid", stringize(region->getRegionID()));
    }
    LLParcel* parcel = LLViewerParcelMgr::instance().getAgentParcel();
    if (parcel)
    {
        context.emplace("parcel", parcel->getName());
        context.emplace("parcelid", parcel->getLocalID());
    }
    context.emplace("time", LLDate::now().toHTTPDateString("%Y-%m-%dT%H:%M:%S"));
}

std::string getProfileStatsFilename()
{
    std::ostringstream basebuff;
    // viewer build
    basebuff << "profile.v" << LLVersionInfo::instance().getBuild();
    // machine ID: zero-initialize unique_id in case LLMachineID fails
    unsigned char unique_id[MAC_ADDRESS_BYTES]{};
    LLMachineID::getUniqueID(unique_id, sizeof(unique_id));
    basebuff << ".m" << LL::hexdump(unique_id, sizeof(unique_id));
    // region ID
    LLViewerRegion *region = gAgent.getRegion();
    basebuff << ".r" << (region? region->getRegionID() : LLUUID());
    // local parcel ID
    LLParcel* parcel = LLViewerParcelMgr::instance().getAgentParcel();
    basebuff << ".p" << (parcel? parcel->getLocalID() : 0);
    // date/time -- omit seconds for now
    auto now = LLDate::now();
    basebuff << ".t" << now.toHTTPDateString("%Y-%m-%dT%H-%M-");
    // put this candidate file in our logs directory
    auto base = gDirUtilp->getExpandedFilename(LL_PATH_LOGS, basebuff.str());
    S32 sec;
    now.split(nullptr, nullptr, nullptr, nullptr, nullptr, &sec);
    // Loop over finished filename, incrementing sec until we find one that
    // doesn't yet exist. Should rarely loop (only if successive calls within
    // same second), may produce (e.g.) sec==61, but avoids collisions and
    // preserves chronological filename sort order.
    std::string name;
    do
    {
        // base + missing 2-digit seconds, append ".json"
        // post-increment sec in case we have to try again
        name = stringize(base, std::setw(2), std::setfill('0'), sec++, ".json");
    } while (LLFile::exists(name));
    return name;
}

void display_cube_face()
{
    LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Render Cube Face");
    LL_PROFILE_GPU_ZONE("display cube face");

    llassert(!gSnapshot);
    llassert(!gTeleportDisplay);
    llassert(LLStartUp::getStartupState() >= STATE_PRECACHE);
    llassert(!LLAppViewer::instance()->logoutRequestSent());
    llassert(!gRestoreGL);

    LLViewerCamera& camera = LLViewerCamera::instance();

    LLGLSDefault gls_default;
    LLGLDepthTest gls_depth(GL_TRUE, GL_TRUE, GL_LEQUAL);

    LLVertexBuffer::unbind();

    gPipeline.disableLights();

    gPipeline.mBackfaceCull = true;

    gViewerWindow->setup3DViewport();

    disable_hud_render_types();

    display_update_camera();

    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Env Update");
        // update all the sky/atmospheric/water settings
        LLEnvironment::instance().update(&camera);
    }

    LLSpatialGroup::sNoDelete = true;

    const S32 occlusion = LLPipeline::sUseOcclusion;
    LLPipeline::sUseOcclusion = 0; // occlusion data is from main camera point of view, don't read or write it during cube snapshots

    static LLCullResult result;
    LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;
    LLPipeline::sUnderWaterRender = camera.cameraUnderWater();
    gPipeline.updateCull(camera, result);

    gGL.setColorMask(true, true);

    glClearColor(0.f, 0.f, 0.f, 0.f);
    gPipeline.generateSunShadow(camera);

    LLRenderTarget::ensureBackbufferBound();
    glClear(GL_DEPTH_BUFFER_BIT);

    {
        LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;
        gPipeline.stateSort(camera, result);
    }

    LLPipeline::sUseOcclusion = occlusion;

    LLAppViewer::instance()->pingMainloopTimeout("Display:RenderStart");

    LLPipeline::sUnderWaterRender = camera.cameraUnderWater();

    clear_deferred_screen_target();

    LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;

    gPipeline.renderGeomDeferred(camera);

    gPipeline.mRT->deferredScreen.flush();

    gPipeline.renderDeferredLighting();

    LLPipeline::sUnderWaterRender = false;

    LLSpatialGroup::sNoDelete = false;
    gPipeline.clearReferences();
}

void render_hud_attachments()
{
    LLPerfStats::RecordSceneTime T ( LLPerfStats::StatType_t::RENDER_HUDS); // render time capture - Primary contributor to HUDs (though these end up in render batches)
    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.pushMatrix();
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.pushMatrix();

    glm::mat4 current_proj = get_current_projection();
    glm::mat4 current_mod = get_current_modelview();

    // clamp target zoom level to reasonable values
//  gAgentCamera.mHUDTargetZoom = llclamp(gAgentCamera.mHUDTargetZoom, 0.1f, 1.f);
// [RLVa:KB] - Checked: 2010-08-22 (RLVa-1.2.1a) | Modified: RLVa-1.0.0c
    gAgentCamera.mHUDTargetZoom = llclamp(gAgentCamera.mHUDTargetZoom, (!gRlvAttachmentLocks.hasLockedHUD()) ? 0.1f : 0.85f, 1.f);
// [/RLVa:KB]

    // smoothly interpolate current zoom level
    gAgentCamera.mHUDCurZoom = lerp(gAgentCamera.mHUDCurZoom, gAgentCamera.getAgentHUDTargetZoom(), LLSmoothInterpolation::getInterpolant(0.03f));

    if (LLPipeline::sShowHUDAttachments && !gDisconnected && setup_hud_matrices())
    {
        LLPipeline::sRenderingHUDs = true;
        LLCamera hud_cam = *LLViewerCamera::getInstance();
        hud_cam.setOrigin(-1.f, 0.f, 0.f);
        hud_cam.setAxes(LLVector3(1.f, 0.f, 0.f), LLVector3(0.f, 1.f, 0.f), LLVector3(0.f, 0.f, 1.f));
        LLViewerCamera::updateFrustumPlanes(hud_cam, true);

        static LLCachedControl<bool> render_hud_particles(gSavedSettings, "RenderHUDParticles", false);
        bool render_particles = gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_PARTICLES) && render_hud_particles;

        //only render hud objects
        gPipeline.pushRenderTypeMask();

        // turn off everything
        gPipeline.andRenderTypeMask(LLPipeline::END_RENDER_TYPES);
        // turn on HUD
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_HUD);
        // turn on HUD particles
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_HUD_PARTICLES);

        // if particles are off, turn off hud-particles as well
        if (!render_particles)
        {
            // turn back off HUD particles
            gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_HUD_PARTICLES);
        }

        bool has_ui = gPipeline.hasRenderDebugFeatureMask(LLPipeline::RENDER_DEBUG_FEATURE_UI);
        if (has_ui)
        {
            gPipeline.toggleRenderDebugFeature(LLPipeline::RENDER_DEBUG_FEATURE_UI);
        }

        S32 use_occlusion = LLPipeline::sUseOcclusion;
        LLPipeline::sUseOcclusion = 0;

        //cull, sort, and render hud objects
        static LLCullResult result;
        LLSpatialGroup::sNoDelete = true;

        LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;
        gPipeline.updateCull(hud_cam, result, true);

        // Toggle render types
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_BUMP);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_SIMPLE);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_VOLUME);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_ALPHA);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_ALPHA_PRE_WATER);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_ALPHA_MASK);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_FULLBRIGHT_ALPHA_MASK);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_FULLBRIGHT);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_GLTF_PBR);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_GLTF_PBR_ALPHA_MASK);

        // Toggle render passes
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_ALPHA);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_ALPHA_MASK);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_BUMP);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_MATERIAL);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_FULLBRIGHT);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_FULLBRIGHT_ALPHA_MASK);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_FULLBRIGHT_SHINY);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_SHINY);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_INVISIBLE);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_INVISI_SHINY);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_GLTF_PBR);
        gPipeline.toggleRenderType(LLPipeline::RENDER_TYPE_PASS_GLTF_PBR_ALPHA_MASK);

        gPipeline.stateSort(hud_cam, result);

        gPipeline.renderGeomPostDeferred(hud_cam);

        LLSpatialGroup::sNoDelete = false;
        //gPipeline.clearReferences();

        render_hud_elements();

        //restore type mask
        gPipeline.popRenderTypeMask();

        if (has_ui)
        {
            gPipeline.toggleRenderDebugFeature(LLPipeline::RENDER_DEBUG_FEATURE_UI);
        }
        LLPipeline::sUseOcclusion = use_occlusion;
        LLPipeline::sRenderingHUDs = false;
    }
    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.popMatrix();
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.popMatrix();

    set_current_projection(current_proj);
    set_current_modelview(current_mod);
}

LLRect get_whole_screen_region()
{
    // <FS:Ansariel> Factor out calls to getInstance
    LLViewerCamera& camera = LLViewerCamera::instance();

    LLRect whole_screen = gViewerWindow->getWorldViewRectScaled();

    // apply camera zoom transform (for high res screenshots)
    F32 zoom_factor = camera.getZoomFactor(); // <FS:Ansariel> Factor out calls to getInstance
    S16 sub_region = camera.getZoomSubRegion(); // <FS:Ansariel> Factor out calls to getInstance
    if (zoom_factor > 1.f)
    {
        S32 num_horizontal_tiles = llceil(zoom_factor);
        S32 tile_width = ll_round((F32)gViewerWindow->getWorldViewWidthScaled() / zoom_factor);
        S32 tile_height = ll_round((F32)gViewerWindow->getWorldViewHeightScaled() / zoom_factor);
        int tile_y = sub_region / num_horizontal_tiles;
        int tile_x = sub_region - (tile_y * num_horizontal_tiles);

        whole_screen.setLeftTopAndSize(tile_x * tile_width, gViewerWindow->getWorldViewHeightScaled() - (tile_y * tile_height), tile_width, tile_height);
    }
    return whole_screen;
}

bool get_hud_matrices(const LLRect& screen_region, glm::mat4 &proj, glm::mat4&model)
{
    if (isAgentAvatarValid() && gAgentAvatarp->hasHUDAttachment())
    {
        const S32 region_width = screen_region.getWidth();
        const S32 region_height = screen_region.getHeight();
        const S32 world_width = gViewerWindow->getWorldViewWidthScaled();
        const S32 world_height = gViewerWindow->getWorldViewHeightScaled();
        if (region_width <= 0 || region_height <= 0 || world_width <= 0 || world_height <= 0)
        {
            return false;
        }

        F32 zoom_level = gAgentCamera.mHUDCurZoom;
        LLBBox hud_bbox = gAgentAvatarp->getHUDBBox();

        F32 hud_depth = llmax(1.f, hud_bbox.getExtentLocal().mV[VX] * 1.1f);

        F32 aspect_ratio = LLViewerCamera::getInstance()->getAspect();
        proj = glm::ortho(-0.5f * aspect_ratio, 0.5f * aspect_ratio, -0.5f, 0.5f, 0.f, hud_depth);
        proj[2][2] = -0.01f;

        F32 scale_x = static_cast<F32>(world_width) / static_cast<F32>(region_width);
        F32 scale_y = static_cast<F32>(world_height) / static_cast<F32>(region_height);

        glm::mat4 mat = glm::identity<glm::mat4>();
        mat = glm::translate(mat,
            glm::vec3(clamp_rescale(static_cast<F32>(screen_region.getCenterX() - screen_region.mLeft), 0.f, static_cast<F32>(world_width), 0.5f * scale_x * aspect_ratio, -0.5f * scale_x * aspect_ratio),
                clamp_rescale(static_cast<F32>(screen_region.getCenterY() - screen_region.mBottom), 0.f, static_cast<F32>(world_height), 0.5f * scale_y, -0.5f * scale_y),
                0.f));
        mat = glm::scale(mat, glm::vec3(scale_x, scale_y, 1.f));
        proj *= mat;

        F32 hud_slide_dx = 0.f;
        F32 hud_slide_dy = 0.f;
        PrismAutoHide::getHUDSlideOffset(aspect_ratio, hud_slide_dx, hud_slide_dy);
        if (hud_slide_dx != 0.f || hud_slide_dy != 0.f)
        {
            proj = glm::translate(proj, glm::vec3(hud_slide_dx, hud_slide_dy, 0.f));
        }

        glm::mat4 tmp_model = glm::make_mat4(OGL_TO_CFR_ROTATION);
        mat = glm::identity<glm::mat4>();
        mat = glm::translate(mat, glm::vec3(-hud_bbox.getCenterLocal().mV[VX] + (hud_depth * 0.5f), 0.f, 0.f));
        mat = glm::scale(mat, glm::vec3(zoom_level));
        tmp_model *= mat;
        model = tmp_model;

        return true;
    }
    else
    {
        return false;
    }
}

bool get_hud_matrices(glm::mat4 &proj, glm::mat4&model)
{
    LLRect whole_screen = get_whole_screen_region();
    return get_hud_matrices(whole_screen, proj, model);
}

bool setup_hud_matrices()
{
    LLRect whole_screen = get_whole_screen_region();
    return setup_hud_matrices(whole_screen);
}

bool setup_hud_matrices(const LLRect& screen_region)
{
    glm::mat4 proj, model;
    bool result = get_hud_matrices(screen_region, proj, model);
    if (!result) return result;

    // set up transform to keep HUD objects in front of camera
    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.loadMatrix(glm::value_ptr(proj));
    set_current_projection(proj);

    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.loadMatrix(glm::value_ptr(model));
    set_current_modelview(model);
    return true;
}

void render_ui(F32 /*zoom_factor*/, int /*subfield*/)
{
    LLPerfStats::RecordSceneTime T ( LLPerfStats::StatType_t::RENDER_UI ); // render time capture - Primary UI stat can have HUD time overlap (TODO)
    LL_PROFILE_ZONE_SCOPED_CATEGORY_UI; //LL_RECORD_BLOCK_TIME(FTM_RENDER_UI);
    LL_PROFILE_GPU_ZONE("ui");
    LLGLState::checkStates();

    glm::mat4 saved_view = get_current_modelview();

    if (!gSnapshot)
    {
        gGL.matrixMode(LLRender::MM_MODELVIEW);
        gGL.pushMatrix();
        gGL.loadMatrix(gGLLastModelView);
        set_current_modelview(glm::make_mat4(gGLLastModelView));
    }

    if (LLSceneMonitor::getInstance()->needsUpdate())
    {
        gGL.matrixMode(LLRender::MM_MODELVIEW);
        gGL.pushMatrix();
        gViewerWindow->setup2DRender();
        LLSceneMonitor::getInstance()->compare();
        gViewerWindow->setup3DRender();
        gGL.matrixMode(LLRender::MM_MODELVIEW);
        gGL.popMatrix();
    }

    if (!gDisconnected)
    {
        // apply gamma correction and post effects
        gPipeline.renderFinalize();
    }
    else
    {
        LLRenderTarget::ensureBackbufferBound();
        gGL.setColorMask(true, true);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }

    {
        LLGLState::checkStates();

        LL_PROFILE_ZONE_NAMED_CATEGORY_UI("HUD");
        render_hud_elements();
// [RLVa:KB] - Checked: RLVa-2.2 (@setoverlay)
        if (RlvActions::hasBehaviour(RLV_BHVR_SETOVERLAY))
        {
            LLVfxManager::instance().runEffect(EVisualEffect::RlvOverlay);
        }
// [/RLVa:KB]
        LLGLState::checkStates();
        render_hud_attachments();

        LLGLState::checkStates();

        LLGLSDefault gls_default;
        LLGLSUIDefault gls_ui;
        {
            gPipeline.disableLights();
        }

        const bool show_ui = gPipeline.hasRenderDebugFeatureMask(LLPipeline::RENDER_DEBUG_FEATURE_UI);
        if (show_ui)
        {
            if (!gDisconnected)
            {
                LL_PROFILE_ZONE_NAMED_CATEGORY_UI("UI 3D"); //LL_RECORD_BLOCK_TIME(FTM_RENDER_UI_3D);
                LLGLState::checkStates();
                render_ui_3d();
                LLGLState::checkStates();
            }
            else
            {
                render_disconnected_background();
            }

            {
                LL_PROFILE_ZONE_NAMED_CATEGORY_UI("UI 2D"); //LL_RECORD_BLOCK_TIME(FTM_RENDER_UI_2D);
                LLHUDObject::renderAll();
                render_ui_2d();
            }
        }
        else
        {
            // Make sure particle effects disappear when UI is disabled
            LLHUDObject::renderAllForTimer();
        }

        gViewerWindow->setup2DRender();
        gViewerWindow->updateDebugText();
        gViewerWindow->drawDebugText();
    }

    if (!gSnapshot)
    {
        set_current_modelview(saved_view);
        gGL.matrixMode(LLRender::MM_MODELVIEW);
        gGL.popMatrix();
    }
}

void swap()
{
    LLPerfStats::RecordSceneTime T ( LLPerfStats::StatType_t::RENDER_SWAP ); // render time capture - Swap buffer time - can signify excessive data transfer to/from GPU
    LL_PROFILE_ZONE_NAMED_CATEGORY_DISPLAY("Swap");
    LL_PROFILE_GPU_ZONE("swap");
    if (gDisplaySwapBuffers)
    {
        LLRenderTarget::ensureBackbufferBound();
        gViewerWindow->getWindow()->swapBuffers();
    }
    gDisplaySwapBuffers = true;
}

void renderCoordinateAxes()
{
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
    gGL.begin(LLRender::LINES);
        gGL.color3f(1.0f, 0.0f, 0.0f);   // i direction = X-Axis = red
        gGL.vertex3f(0.0f, 0.0f, 0.0f);
        gGL.vertex3f(2.0f, 0.0f, 0.0f);
        gGL.vertex3f(3.0f, 0.0f, 0.0f);
        gGL.vertex3f(5.0f, 0.0f, 0.0f);
        gGL.vertex3f(6.0f, 0.0f, 0.0f);
        gGL.vertex3f(8.0f, 0.0f, 0.0f);
        // Make an X
        gGL.vertex3f(11.0f, 1.0f, 1.0f);
        gGL.vertex3f(11.0f, -1.0f, -1.0f);
        gGL.vertex3f(11.0f, 1.0f, -1.0f);
        gGL.vertex3f(11.0f, -1.0f, 1.0f);

        gGL.color3f(0.0f, 1.0f, 0.0f);   // j direction = Y-Axis = green
        gGL.vertex3f(0.0f, 0.0f, 0.0f);
        gGL.vertex3f(0.0f, 2.0f, 0.0f);
        gGL.vertex3f(0.0f, 3.0f, 0.0f);
        gGL.vertex3f(0.0f, 5.0f, 0.0f);
        gGL.vertex3f(0.0f, 6.0f, 0.0f);
        gGL.vertex3f(0.0f, 8.0f, 0.0f);
        // Make a Y
        gGL.vertex3f(1.0f, 11.0f, 1.0f);
        gGL.vertex3f(0.0f, 11.0f, 0.0f);
        gGL.vertex3f(-1.0f, 11.0f, 1.0f);
        gGL.vertex3f(0.0f, 11.0f, 0.0f);
        gGL.vertex3f(0.0f, 11.0f, 0.0f);
        gGL.vertex3f(0.0f, 11.0f, -1.0f);

        gGL.color3f(0.0f, 0.0f, 1.0f);   // Z-Axis = blue
        gGL.vertex3f(0.0f, 0.0f, 0.0f);
        gGL.vertex3f(0.0f, 0.0f, 2.0f);
        gGL.vertex3f(0.0f, 0.0f, 3.0f);
        gGL.vertex3f(0.0f, 0.0f, 5.0f);
        gGL.vertex3f(0.0f, 0.0f, 6.0f);
        gGL.vertex3f(0.0f, 0.0f, 8.0f);
        // Make a Z
        gGL.vertex3f(-1.0f, 1.0f, 11.0f);
        gGL.vertex3f(1.0f, 1.0f, 11.0f);
        gGL.vertex3f(1.0f, 1.0f, 11.0f);
        gGL.vertex3f(-1.0f, -1.0f, 11.0f);
        gGL.vertex3f(-1.0f, -1.0f, 11.0f);
        gGL.vertex3f(1.0f, -1.0f, 11.0f);
    gGL.end();
}


void draw_axes()
{
    LLGLSUIDefault gls_ui;
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
    // A vertical white line at origin
    LLVector3 v = gAgent.getPositionAgent();
    gGL.begin(LLRender::LINES);
        gGL.color3f(1.0f, 1.0f, 1.0f);
        gGL.vertex3f(0.0f, 0.0f, 0.0f);
        gGL.vertex3f(0.0f, 0.0f, 40.0f);
    gGL.end();
    // Some coordinate axes
    gGL.pushMatrix();
        gGL.translatef( v.mV[VX], v.mV[VY], v.mV[VZ] );
        renderCoordinateAxes();
    gGL.popMatrix();
}

// <FS:PP> Render chat range spheres in 3D world
static void renderChatRangeSphere(const LLVector3& center, F32 radius, const LLColor4& color)
{
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.pushMatrix();
    {
        gGL.translatef(center.mV[VX], center.mV[VY], center.mV[VZ]);
        gDebugProgram.bind();
        LLGLEnable blend(GL_BLEND);
        LLGLDepthTest depth(GL_TRUE, GL_TRUE);
        gGL.color4fv(color.mV);
        gGL.diffuseColor4fv(color.mV);
        gGL.pushMatrix();
        {
            gGL.scalef(radius, radius, radius);
            glCullFace(GL_FRONT);
            gSphere.render();
            glCullFace(GL_BACK);
            gSphere.render();
        }
        gGL.popMatrix();
        gUIProgram.bind();
        gGL.color4fv(LLColor4::white.mV);
        gGL.diffuseColor4fv(LLColor4::white.mV);
    }
    gGL.popMatrix();
}

static void drawChatRangeSpheres()
{
    if (!isAgentAvatarValid())
    {
        return;
    }

    LFSimFeatureHandler& simfeatures = LFSimFeatureHandler::instance();
    F32 whisper_range = (F32)simfeatures.whisperRange();
    F32 say_range = (F32)simfeatures.sayRange();
    F32 shout_range = (F32)simfeatures.shoutRange();

    LLVector3 avatar_pos = gAgent.getPositionAgent();
    static LLUIColor whisper_color = LLUIColorTable::instance().getColor("MapWhisperRingColor", LLColor4::blue);
    static LLUIColor say_color = LLUIColorTable::instance().getColor("MapChatRingColor", LLColor4::yellow);
    static LLUIColor shout_color = LLUIColorTable::instance().getColor("MapShoutRingColor", LLColor4::red);
    renderChatRangeSphere(avatar_pos, whisper_range, whisper_color);
    renderChatRangeSphere(avatar_pos, say_range, say_color);
    renderChatRangeSphere(avatar_pos, shout_range, shout_color);
}
// </FS:PP>

void render_ui_3d()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_UI;
    LLGLSPipeline gls_pipeline;

    //////////////////////////////////////
    //
    // Render 3D UI elements
    // NOTE: zbuffer is cleared before we get here by LLDrawPoolHUD,
    //       so 3d elements requiring Z buffer are moved to LLDrawPoolHUD
    //

    /////////////////////////////////////////////////////////////
    //
    // Render 2.5D elements (2D elements in the world)
    // Stuff without z writes
    //

    // Debugging stuff goes before the UI.

    stop_glerror();

    gUIProgram.bind();
    gGL.color4f(1.f, 1.f, 1.f, 1.f);

    // Coordinate axes
    static LLCachedControl<bool> show_axes(gSavedSettings, "ShowAxes");
    if (show_axes())
    {
        draw_axes();
    }

    // <FS:PP> Render chat range spheres in 3D world
    static LLCachedControl<bool> show_spheres(gSavedSettings, "FSShowChatRangeSpheres", false);
    if (show_spheres())
    {
        drawChatRangeSpheres();
    }
    // </FS:PP>

    gViewerWindow->renderSelections(false, false, true); // Non HUD call in render_hud_elements

    // Render debugging beacons.
    gObjectList.renderObjectBeacons();
    gObjectList.resetObjectBeacons();
    gSky.addSunMoonBeacons();

    stop_glerror();
}

void render_ui_2d()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_UI;
    LLGLSUIDefault gls_ui;

    /////////////////////////////////////////////////////////////
    //
    // Render 2D UI elements that overlay the world (no z compare)

    //  Disable wireframe mode below here, as this is HUD/menus
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

    //  Menu overlays, HUD, etc
    gViewerWindow->setup2DRender();

    // <FS:Ansariel> Factor out instance() call
    //F32 zoom_factor = LLViewerCamera::getInstance()->getZoomFactor();
    //S16 sub_region = LLViewerCamera::getInstance()->getZoomSubRegion();
    LLViewerCamera& camera = LLViewerCamera::instance();
    F32 zoom_factor = camera.getZoomFactor();
    S16 sub_region = camera.getZoomSubRegion();
    LLVector2& ui_scale_factor = LLUI::getScaleFactor();

    if (zoom_factor > 1.f)
    {
        //decompose subregion number to x and y values
        int pos_y = sub_region / llceil(zoom_factor);
        int pos_x = sub_region - (pos_y*llceil(zoom_factor));
        // offset for this tile
        LLFontGL::sCurOrigin.mX -= ll_round((F32)gViewerWindow->getWindowWidthScaled() * (F32)pos_x / zoom_factor);
        LLFontGL::sCurOrigin.mY -= ll_round((F32)gViewerWindow->getWindowHeightScaled() * (F32)pos_y / zoom_factor);
    }

    stop_glerror();

    // render outline for HUD
    if (isAgentAvatarValid() && gAgentCamera.mHUDCurZoom < 0.98f)
    {
        gUIProgram.bind();
        gGL.pushMatrix();
        S32 half_width = (gViewerWindow->getWorldViewWidthScaled() / 2);
        S32 half_height = (gViewerWindow->getWorldViewHeightScaled() / 2);
        gGL.scalef(ui_scale_factor.mV[VX], ui_scale_factor.mV[VY], 1.f);
        gGL.translatef((F32)half_width, (F32)half_height, 0.f);
        F32 zoom = gAgentCamera.mHUDCurZoom;
        gGL.scalef(zoom,zoom,1.f);
        gGL.color4fv(LLColor4::white.mV);
        gl_rect_2d(-half_width, half_height, half_width, -half_height, false);
        gGL.popMatrix();
        gUIProgram.unbind();
        stop_glerror();
    }


    if (LLPipeline::RenderUIBuffer)
    {
        if (LLView::sIsRectDirty)
        {
            LLView::sIsRectDirty = false;
            LLRect t_rect;

            gPipeline.mUIScreen.bindTarget();
            gGL.setColorMask(true, true);
            {
                constexpr S32 pad = 8;

                LLView::sDirtyRect.mLeft -= pad;
                LLView::sDirtyRect.mRight += pad;
                LLView::sDirtyRect.mBottom -= pad;
                LLView::sDirtyRect.mTop += pad;

                static LLRect last_rect = LLView::sDirtyRect;

                // Union with last rect to avoid mouse trails/artifacts
                LLRect dirty_union(last_rect);
                dirty_union.unionWith(LLView::sDirtyRect);

                t_rect = LLView::sDirtyRect;
                LLView::sDirtyRect = dirty_union;
                last_rect = t_rect;

                LLRect clip_bounds(dirty_union);
                clip_bounds.intersectWith(gViewerWindow->getWindowRectScaled());

                if (clip_bounds.notEmpty())
                {
                    LLScreenClipRect clip_rect(clip_bounds);
                    glClear(GL_COLOR_BUFFER_BIT);
                    gViewerWindow->draw();
                }
            }

            gPipeline.mUIScreen.flush();
            gGL.setColorMask(true, false);

            LLView::sDirtyRect = t_rect;
        }

        LLGLDisable cull(GL_CULL_FACE);
        LLGLDisable blend(GL_BLEND);
        S32 width = gViewerWindow->getWindowWidthScaled();
        S32 height = gViewerWindow->getWindowHeightScaled();
        gGL.getTexUnit(0)->bind(&gPipeline.mUIScreen);
        gUIProgram.bind();
        gGL.begin(LLRender::TRIANGLE_STRIP);
        gGL.color4f(1.f,1.f,1.f,1.f);
        gGL.texCoord2f(0.f, 0.f);         gGL.vertex2i(0, 0);
        gGL.texCoord2f(1.f, 0.f);         gGL.vertex2i(width, 0);
        gGL.texCoord2f(0.f, 1.f);         gGL.vertex2i(0, height);
        gGL.texCoord2f(1.f, 1.f);         gGL.vertex2i(width, height);
        gGL.end();
        gUIProgram.unbind();
    }
    else
    {
        gViewerWindow->draw();
    }

    // reset current origin for font rendering, in case of tiling render
    LLFontGL::sCurOrigin.set(0, 0);
}

void render_disconnected_background()
{
    gUIProgram.bind();

    gGL.color4f(1.f, 1.f, 1.f, 1.f);
    if (!gDisconnectedImagep && gDisconnected)
    {
        LL_INFOS() << "Loading last bitmap..." << LL_ENDL;

        std::string temp_str;
        temp_str = gDirUtilp->getLindenUserDir() + gDirUtilp->getDirDelimiter() + LLStartUp::getScreenLastFilename();

        LLPointer<LLImagePNG> image_png = new LLImagePNG;
        if (!image_png->load(temp_str))
        {
            gUIProgram.unbind();
            return;
        }

        LLPointer<LLImageRaw> raw = new LLImageRaw;
        if (!image_png->decode(raw, 0.0f) || raw->isBufferInvalid() || raw->getData() == nullptr)
        {
            LL_INFOS() << "Bitmap decode failed" << LL_ENDL;
            gDisconnectedImagep = nullptr;
            gUIProgram.unbind();
            return;
        }

        U8* rawp = raw->getData();
        const S32 components = raw->getComponents();
        const S64 npixels = static_cast<S64>(raw->getWidth()) * static_cast<S64>(raw->getHeight());
        const S64 required_bytes = npixels * static_cast<S64>(components);
        if ((components == 3 || components == 4) && required_bytes > 0 && required_bytes <= static_cast<S64>(raw->getDataSize()))
        {
            for (S64 i = 0; i < npixels; ++i)
            {
                const S32 sum = (rawp[0] + rawp[1] + rawp[2]) / 3;
                rawp[0] = static_cast<U8>((sum * 6 + rawp[0]) / 7);
                rawp[1] = static_cast<U8>((sum * 6 + rawp[1]) / 7);
                rawp[2] = static_cast<U8>((sum * 6 + rawp[2]) / 7);
                rawp += components;
            }
        }

        raw->expandToPowerOfTwo();
        gDisconnectedImagep = LLViewerTextureManager::getLocalTexture(raw.get(), false);
        gStartTexture = gDisconnectedImagep;
        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
    }

    // Make sure the progress view always fills the entire window.
    S32 width = gViewerWindow->getWindowWidthScaled();
    S32 height = gViewerWindow->getWindowHeightScaled();

    if (gDisconnectedImagep)
    {
        LLGLSUIDefault gls_ui;
        gViewerWindow->setup2DRender();
        gGL.pushMatrix();
        {
            // scale ui to reflect UIScaleFactor
            // this can't be done in setup2DRender because it requires a
            // pushMatrix/popMatrix pair
            const LLVector2& display_scale = gViewerWindow->getDisplayScale();
            gGL.scalef(display_scale.mV[VX], display_scale.mV[VY], 1.f);

            gGL.getTexUnit(0)->bind(gDisconnectedImagep);
            gGL.color4f(1.f, 1.f, 1.f, 1.f);
            gl_rect_2d_simple_tex(width, height);
            gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        }
        gGL.popMatrix();
    }
    gGL.flush();

    gUIProgram.unbind();
}

void display_cleanup()
{
    PrismFrameTracker::instance().shutdown();
    gDisconnectedImagep = nullptr;
}
