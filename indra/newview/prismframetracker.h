#ifndef LL_PRISM_FRAME_TRACKER_H
#define LL_PRISM_FRAME_TRACKER_H

#include "stdtypes.h"

// Zero-stall 4-frame ring-buffered GPU timestamp (GL_TIMESTAMP) + CPU frame-time CSV logger.
// Writes %APPDATA%\BellaFirestorm_x64\logs\prism_frames.csv when enabled so Prism can be
// compared head-to-head against Aurora Viewer on avg FPS, p95, p99 (1% low), and p99.9 (0.1% low).
class PrismFrameTracker
{
public:
    enum Stage : U32
    {
        STAGE_FRAME = 0,
        STAGE_PRESKIN,
        STAGE_PREZ,
        STAGE_GBUF,
        STAGE_SSAO_SUN,
        STAGE_COUNT
    };

    static PrismFrameTracker& instance();

    void beginFrame(bool enabled);
    void beginStage(Stage stage);
    void endStage(Stage stage);
    void endFrame(U32 frame_count, U32 visible_avatars, U32 preskin_tasks, U32 vram_used_mb);
    void releaseGLQueries();
    void shutdown();

private:
    PrismFrameTracker() = default;
    ~PrismFrameTracker();

    static constexpr U32 kFrames = 4u;
    static constexpr U32 kQueriesPerStage = 2u; // [0] = start timestamp, [1] = end timestamp

    U32  mQueries[kFrames][STAGE_COUNT][kQueriesPerStage] = {};
    bool mStageRecorded[kFrames][STAGE_COUNT] = {};
    U32  mMetaFrame[kFrames] = {};
    U32  mMetaAvatars[kFrames] = {};
    U32  mMetaPreSkinTasks[kFrames] = {};
    U32  mMetaVramMB[kFrames] = {};
    U64  mCpuStartTicks[kFrames] = {};
    F64  mCpuFrameMs[kFrames] = {};

    U32  mWriteIdx = 0u;
    bool mActiveThisFrame = false;
    bool mQueriesReady = false;
    U32  mFramesSubmitted = 0u;
    void* mCsvFile = nullptr;
};

#endif // LL_PRISM_FRAME_TRACKER_H
