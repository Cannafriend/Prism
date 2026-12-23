#ifndef LL_LLVRAMBUDGET_H
#define LL_LLVRAMBUDGET_H

#include "stdtypes.h"

// Live VRAM usage and budget monitor with 60-second sliding-minimum BudgetFloor hysteresis.
// Queries Windows DXGI IDXGIAdapter3::QueryVideoMemoryInfo (1 Hz) with GL_NVX_gpu_memory_info
// and GL_ATI_meminfo fallbacks. Budget drops apply immediately; rises must hold for 60 seconds
// to prevent blurry-to-sharp texture thrashing when multiple viewers or apps share the GPU.
class LLVRAMBudget
{
public:
    struct Snapshot
    {
        bool valid = false;
        bool hasUsage = false;
        F32  usageMB = 0.f;
        F32  rawBudgetMB = 0.f;
        F32  floorBudgetMB = 0.f;
        const char* source = "none";
    };

    static const Snapshot& poll();
    static void shutdown();
};

#endif // LL_LLVRAMBUDGET_H
