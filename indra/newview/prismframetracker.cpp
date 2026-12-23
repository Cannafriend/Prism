#include "llviewerprecompiledheaders.h"

#include "prismframetracker.h"

#include "lldir.h"
#include "llgl.h"
#include "llglheaders.h"

#include <chrono>
#include <cstdio>

#if LL_WINDOWS
#include <windows.h>
#endif

namespace
{
    inline U64 queryNowTicks()
    {
#if LL_WINDOWS
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        return static_cast<U64>(li.QuadPart);
#else
        return static_cast<U64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
    }

    inline F64 ticksToMs(U64 delta_ticks)
    {
#if LL_WINDOWS
        static F64 sInvFreqMs = 0.0;
        if (sInvFreqMs == 0.0)
        {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            sInvFreqMs = (freq.QuadPart > 0) ? (1000.0 / static_cast<F64>(freq.QuadPart)) : 0.0;
        }
        return static_cast<F64>(delta_ticks) * sInvFreqMs;
#else
        return static_cast<F64>(delta_ticks) * 1e-6;
#endif
    }
}

PrismFrameTracker& PrismFrameTracker::instance()
{
    static PrismFrameTracker sInstance;
    return sInstance;
}

PrismFrameTracker::~PrismFrameTracker()
{
    shutdown();
}

void PrismFrameTracker::beginFrame(bool enabled)
{
    mActiveThisFrame = enabled && gGLManager.mInited && glQueryCounter && glGenQueries && glGetQueryObjectui64v && glGetQueryObjectuiv;
    if (!mActiveThisFrame)
    {
        if (mCsvFile)
        {
            std::fflush(static_cast<FILE*>(mCsvFile));
        }
        return;
    }

    if (!mQueriesReady)
    {
        glGenQueries(
            static_cast<GLsizei>(kFrames * STAGE_COUNT * kQueriesPerStage),
            reinterpret_cast<GLuint*>(mQueries));
        mQueriesReady = true;
    }

    if (!mCsvFile && gDirUtilp)
    {
        const std::string path = gDirUtilp->getExpandedFilename(LL_PATH_LOGS, "prism_frames.csv");
        FILE* f = nullptr;
#if LL_WINDOWS
        fopen_s(&f, path.c_str(), "w");
#else
        f = std::fopen(path.c_str(), "w");
#endif
        if (f)
        {
            std::fprintf(f,
                "frame,cpu_frame_ms,gpu_frame_ms,gpu_preskin_ms,gpu_prez_ms,gpu_gbuf_ms,gpu_ssao_sun_ms,"
                "visible_avatars,preskin_tasks,vram_used_mb\n");
            mCsvFile = f;
            LL_INFOS("Perf") << "PrismFrameTracker logging per-frame CSV to " << path << LL_ENDL;
        }
    }

    for (U32 s = 0; s < STAGE_COUNT; ++s)
    {
        mStageRecorded[mWriteIdx][s] = false;
    }
    mCpuStartTicks[mWriteIdx] = queryNowTicks();
    beginStage(STAGE_FRAME);
}

void PrismFrameTracker::beginStage(Stage stage)
{
    if (!mActiveThisFrame || stage >= STAGE_COUNT)
    {
        return;
    }
    glQueryCounter(mQueries[mWriteIdx][stage][0], GL_TIMESTAMP);
}

void PrismFrameTracker::endStage(Stage stage)
{
    if (!mActiveThisFrame || stage >= STAGE_COUNT)
    {
        return;
    }
    glQueryCounter(mQueries[mWriteIdx][stage][1], GL_TIMESTAMP);
    mStageRecorded[mWriteIdx][stage] = true;
}

void PrismFrameTracker::endFrame(U32 frame_count, U32 visible_avatars, U32 preskin_tasks, U32 vram_used_mb)
{
    if (!mActiveThisFrame)
    {
        return;
    }

    endStage(STAGE_FRAME);
    mCpuFrameMs[mWriteIdx] = ticksToMs(queryNowTicks() - mCpuStartTicks[mWriteIdx]);
    mMetaFrame[mWriteIdx] = frame_count;
    mMetaAvatars[mWriteIdx] = visible_avatars;
    mMetaPreSkinTasks[mWriteIdx] = preskin_tasks;
    mMetaVramMB[mWriteIdx] = vram_used_mb;

    // Non-blocking readback from the oldest slot in the 4-frame ring
    if (mFramesSubmitted >= kFrames - 1u && mCsvFile)
    {
        const U32 read_idx = (mWriteIdx + 1u) % kFrames;
        GLuint avail = GL_FALSE;
        if (mStageRecorded[read_idx][STAGE_FRAME])
        {
            glGetQueryObjectuiv(mQueries[read_idx][STAGE_FRAME][1], GL_QUERY_RESULT_AVAILABLE, &avail);
        }
        if (avail == GL_TRUE)
        {
            F64 gpu_ms[STAGE_COUNT];
            for (U32 s = 0; s < STAGE_COUNT; ++s)
            {
                gpu_ms[s] = -1.0;
                if (!mStageRecorded[read_idx][s])
                {
                    continue;
                }
                GLuint end_avail = GL_FALSE;
                glGetQueryObjectuiv(mQueries[read_idx][s][1], GL_QUERY_RESULT_AVAILABLE, &end_avail);
                if (end_avail == GL_TRUE)
                {
                    GLuint64 t0 = 0;
                    GLuint64 t1 = 0;
                    glGetQueryObjectui64v(mQueries[read_idx][s][0], GL_QUERY_RESULT, &t0);
                    glGetQueryObjectui64v(mQueries[read_idx][s][1], GL_QUERY_RESULT, &t1);
                    if (t1 >= t0)
                    {
                        gpu_ms[s] = static_cast<F64>(t1 - t0) * 1e-6;
                    }
                }
            }
            std::fprintf(static_cast<FILE*>(mCsvFile),
                "%u,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%u,%u,%u\n",
                mMetaFrame[read_idx],
                mCpuFrameMs[read_idx],
                gpu_ms[STAGE_FRAME],
                gpu_ms[STAGE_PRESKIN],
                gpu_ms[STAGE_PREZ],
                gpu_ms[STAGE_GBUF],
                gpu_ms[STAGE_SSAO_SUN],
                mMetaAvatars[read_idx],
                mMetaPreSkinTasks[read_idx],
                mMetaVramMB[read_idx]);
        }
    }

    mWriteIdx = (mWriteIdx + 1u) % kFrames;
    if (mFramesSubmitted < kFrames)
    {
        ++mFramesSubmitted;
    }
    mActiveThisFrame = false;
}

void PrismFrameTracker::releaseGLQueries()
{
    if (mQueriesReady)
    {
        if (gGLManager.mInited && glDeleteQueries)
        {
            glDeleteQueries(
                static_cast<GLsizei>(kFrames * STAGE_COUNT * kQueriesPerStage),
                reinterpret_cast<const GLuint*>(mQueries));
        }
        mQueriesReady = false;
    }
    for (U32 f = 0u; f < kFrames; ++f)
    {
        for (U32 s = 0u; s < STAGE_COUNT; ++s)
        {
            mQueries[f][s][0] = 0u;
            mQueries[f][s][1] = 0u;
            mStageRecorded[f][s] = false;
        }
    }
    mWriteIdx = 0u;
    mFramesSubmitted = 0u;
    mActiveThisFrame = false;
}

void PrismFrameTracker::shutdown()
{
    if (mCsvFile)
    {
        std::fclose(static_cast<FILE*>(mCsvFile));
        mCsvFile = nullptr;
    }
    releaseGLQueries();
}
