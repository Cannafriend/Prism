#include "linden_common.h"
#include "llvrambudget.h"

#include "llgl.h"
#include "llglheaders.h"
#include "lltimer.h"

#include <algorithm>
#include <cctype>
#include <string>

#if LL_WINDOWS
#include <windows.h>
#include <dxgi1_4.h>
#endif

namespace
{
    constexpr F64 kPollIntervalSec = 1.0;
    constexpr U32 kBudgetRingSize = 60u; // 60 samples at 1 Hz = true 60-second sliding minimum

    LLVRAMBudget::Snapshot sLastSnapshot;
    LLTimer sPollTimer;
    bool sPolledOnce = false;

    F32 sBudgetRing[kBudgetRingSize] = {};
    U32 sBudgetRingCount = 0u;
    U32 sBudgetRingIdx = 0u;

#if LL_WINDOWS
    using CreateDXGIFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    HMODULE sDxgiModule = nullptr;
    IDXGIFactory4* sDxgiFactory = nullptr;
    IDXGIAdapter3* sDxgiAdapter = nullptr;
    bool sDxgiInitAttempted = false;

    std::string toLowerAscii(const std::string& src)
    {
        std::string out = src;
        std::transform(out.begin(), out.end(), out.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    }

    std::string wideDescToLowerAscii(const WCHAR* wdesc)
    {
        if (!wdesc)
        {
            return {};
        }
        std::string out;
        for (const WCHAR* p = wdesc; *p != L'\0'; ++p)
        {
            const unsigned char c = (*p < 128) ? static_cast<unsigned char>(*p) : static_cast<unsigned char>('?');
            out.push_back(static_cast<char>(std::tolower(c)));
        }
        return out;
    }

    bool matchesGLRenderer(const std::string& gl_renderer_lower, const std::string& dxgi_desc_lower)
    {
        if (gl_renderer_lower.empty() || dxgi_desc_lower.empty())
        {
            return false;
        }
        if (gl_renderer_lower.find(dxgi_desc_lower) != std::string::npos
            || dxgi_desc_lower.find(gl_renderer_lower) != std::string::npos)
        {
            return true;
        }
        // Match alphanumeric model tokens (e.g., "4060", "6700", "7900", "3080") when vendor strings differ.
        size_t i = 0u;
        while (i < dxgi_desc_lower.size())
        {
            while (i < dxgi_desc_lower.size() && !std::isdigit(static_cast<unsigned char>(dxgi_desc_lower[i])))
            {
                ++i;
            }
            const size_t start = i;
            while (i < dxgi_desc_lower.size() && std::isdigit(static_cast<unsigned char>(dxgi_desc_lower[i])))
            {
                ++i;
            }
            if ((i - start) >= 3u)
            {
                const std::string token = dxgi_desc_lower.substr(start, i - start);
                if (gl_renderer_lower.find(token) != std::string::npos)
                {
                    return true;
                }
            }
        }
        return false;
    }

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

        const std::string gl_renderer_lower = toLowerAscii(gGLManager.mGLRenderer);
        IDXGIAdapter3* matched_adapter = nullptr;
        IDXGIAdapter3* largest_adapter = nullptr;
        SIZE_T largest_dedicated = 0u;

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
                    const std::string desc_lower = wideDescToLowerAscii(desc.Description);
                    if (!matched_adapter && matchesGLRenderer(gl_renderer_lower, desc_lower))
                    {
                        adapter3->AddRef();
                        matched_adapter = adapter3;
                    }
                    if (!largest_adapter || desc.DedicatedVideoMemory > largest_dedicated)
                    {
                        if (largest_adapter)
                        {
                            largest_adapter->Release();
                        }
                        largest_adapter = adapter3;
                        largest_dedicated = desc.DedicatedVideoMemory;
                    }
                    else
                    {
                        adapter3->Release();
                    }
                }
            }
            adapter1->Release();
        }

        if (matched_adapter)
        {
            if (largest_adapter)
            {
                largest_adapter->Release();
            }
            sDxgiAdapter = matched_adapter;
            return true;
        }
        if (largest_adapter)
        {
            sDxgiAdapter = largest_adapter;
            return true;
        }
        releaseDXGI();
        sDxgiInitAttempted = true;
        return false;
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
        // True 60-element sliding minimum across the last 60 1 Hz samples.
        sBudgetRing[sBudgetRingIdx] = snap.rawBudgetMB;
        sBudgetRingIdx = (sBudgetRingIdx + 1u) % kBudgetRingSize;
        if (sBudgetRingCount < kBudgetRingSize)
        {
            ++sBudgetRingCount;
        }
        F32 min_mb = sBudgetRing[0];
        for (U32 i = 1u; i < sBudgetRingCount; ++i)
        {
            if (sBudgetRing[i] < min_mb)
            {
                min_mb = sBudgetRing[i];
            }
        }
        snap.floorBudgetMB = min_mb;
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
    sBudgetRingCount = 0u;
    sBudgetRingIdx = 0u;
}
