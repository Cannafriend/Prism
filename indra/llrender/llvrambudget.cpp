#include "linden_common.h"
#include "llvrambudget.h"

#include "llgl.h"
#include "llglheaders.h"
#include "lltimer.h"

#if LL_WINDOWS
#include <windows.h>
#include <dxgi1_4.h>
#endif

namespace
{
    constexpr F64 kPollIntervalSec = 1.0;
    constexpr F64 kBudgetFloorHoldSec = 60.0;

    LLVRAMBudget::Snapshot sLastSnapshot;
    LLTimer sPollTimer;
    LLTimer sFloorHoldTimer;
    bool sPolledOnce = false;
    bool sFloorInited = false;
    F32 sFloorBudgetMB = 0.f;

#if LL_WINDOWS
    using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    HMODULE sDxgiModule = nullptr;
    IDXGIFactory4* sDxgiFactory = nullptr;
    IDXGIAdapter3* sDxgiAdapter = nullptr;
    bool sDxgiInitAttempted = false;

    void releaseDXGI()
    {
        if (sDxgiAdapter)
        {
            sDxgiAdapter->Release();
            sDxgiAdapter = nullptr;
        }
        if (sDxgiFactory)
        {
            sDxgiFactory->Release();
            sDxgiFactory = nullptr;
        }
        if (sDxgiModule)
        {
            FreeLibrary(sDxgiModule);
            sDxgiModule = nullptr;
        }
        sDxgiInitAttempted = false;
    }

    bool ensureDXGIAdapter()
    {
        if (sDxgiAdapter)
        {
            return true;
        }
        if (sDxgiInitAttempted)
        {
            return false;
        }
        sDxgiInitAttempted = true;

        sDxgiModule = LoadLibraryW(L"dxgi.dll");
        if (!sDxgiModule)
        {
            return false;
        }
        auto create_factory = reinterpret_cast<CreateDXGIFactory1Fn>(
            GetProcAddress(sDxgiModule, "CreateDXGIFactory1"));
        if (!create_factory)
        {
            releaseDXGI();
            sDxgiInitAttempted = true;
            return false;
        }

        if (FAILED(create_factory(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&sDxgiFactory))) || !sDxgiFactory)
        {
            releaseDXGI();
            sDxgiInitAttempted = true;
            return false;
        }

        // Select the discrete adapter with the largest dedicated VRAM to avoid hybrid iGPU misreporting.
        SIZE_T best_dedicated = 0u;
        IDXGIAdapter3* best_adapter = nullptr;
        for (UINT idx = 0u; ; ++idx)
        {
            IDXGIAdapter1* adapter1 = nullptr;
            if (FAILED(sDxgiFactory->EnumAdapters1(idx, &adapter1)) || !adapter1)
            {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter1->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            {
                IDXGIAdapter3* adapter3 = nullptr;
                if (SUCCEEDED(adapter1->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3))) && adapter3)
                {
                    if (!best_adapter || desc.DedicatedVideoMemory > best_dedicated)
                    {
                        if (best_adapter)
                        {
                            best_adapter->Release();
                        }
                        best_adapter = adapter3;
                        best_dedicated = desc.DedicatedVideoMemory;
                    }
                    else
                    {
                        adapter3->Release();
                    }
                }
            }
            adapter1->Release();
        }

        if (!best_adapter)
        {
            releaseDXGI();
            sDxgiInitAttempted = true;
            return false;
        }
        sDxgiAdapter = best_adapter;
        return true;
    }

    bool queryDXGI(LLVRAMBudget::Snapshot& out)
    {
        if (!ensureDXGIAdapter())
        {
            return false;
        }
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (FAILED(sDxgiAdapter->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        {
            return false;
        }
        if (info.Budget == 0u)
        {
            return false;
        }
        constexpr F64 kInvMB = 1.0 / (1024.0 * 1024.0);
        out.valid = true;
        out.hasUsage = true;
        out.usageMB = static_cast<F32>(static_cast<F64>(info.CurrentUsage) * kInvMB);
        out.rawBudgetMB = static_cast<F32>(static_cast<F64>(info.Budget) * kInvMB);
        out.source = "DXGI";
        return true;
    }
#endif

    bool queryGLMemory(LLVRAMBudget::Snapshot& out)
    {
        if (!gGLManager.mInited)
        {
            return false;
        }
        if (gGLManager.mHasNVXGpuMemoryInfo)
        {
            GLint dedicated_kb = 0;
            GLint avail_kb = 0;
            glGetIntegerv(GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX, &dedicated_kb);
            glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &avail_kb);
            if (dedicated_kb > 0 && avail_kb >= 0 && avail_kb <= dedicated_kb)
            {
                out.valid = true;
                out.hasUsage = true;
                out.rawBudgetMB = static_cast<F32>(dedicated_kb) / 1024.f;
                out.usageMB = static_cast<F32>(dedicated_kb - avail_kb) / 1024.f;
                out.source = "NVX";
                return true;
            }
        }
        if (gGLManager.mHasATIMemInfo && gGLManager.mVRAM > 0u)
        {
            GLint meminfo[4] = {};
            glGetIntegerv(GL_TEXTURE_FREE_MEMORY_ATI, meminfo);
            const F32 total_mb = static_cast<F32>(gGLManager.mVRAM);
            const F32 free_mb = static_cast<F32>(meminfo[0]) / 1024.f;
            if (meminfo[0] > 0 && free_mb <= total_mb)
            {
                out.valid = true;
                out.hasUsage = true;
                out.rawBudgetMB = total_mb;
                out.usageMB = total_mb - free_mb;
                out.source = "ATI";
                return true;
            }
        }
        return false;
    }

    void updateBudgetFloor(LLVRAMBudget::Snapshot& snap)
    {
        if (!snap.valid || snap.rawBudgetMB <= 0.f)
        {
            return;
        }
        if (!sFloorInited || snap.rawBudgetMB < sFloorBudgetMB)
        {
            sFloorBudgetMB = snap.rawBudgetMB;
            sFloorHoldTimer.reset();
            sFloorInited = true;
        }
        else if (sFloorHoldTimer.getElapsedTimeF64() >= kBudgetFloorHoldSec)
        {
            sFloorBudgetMB = snap.rawBudgetMB;
            sFloorHoldTimer.reset();
        }
        snap.floorBudgetMB = sFloorBudgetMB;
    }
}

const LLVRAMBudget::Snapshot& LLVRAMBudget::poll()
{
    if (sPolledOnce && sPollTimer.getElapsedTimeF64() < kPollIntervalSec)
    {
        return sLastSnapshot;
    }
    sPolledOnce = true;
    sPollTimer.reset();

    Snapshot snap;
#if LL_WINDOWS
    if (!queryDXGI(snap))
#endif
    {
        queryGLMemory(snap);
    }

    if (snap.valid)
    {
        updateBudgetFloor(snap);
        sLastSnapshot = snap;
    }
    return sLastSnapshot;
}

void LLVRAMBudget::shutdown()
{
#if LL_WINDOWS
    releaseDXGI();
#endif
    sLastSnapshot = {};
    sPolledOnce = false;
    sFloorInited = false;
    sFloorBudgetMB = 0.f;
}
