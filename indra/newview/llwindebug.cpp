/**
 * @file llwindebug.cpp
 * @brief Windows debugging and minidump generation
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

#include "llwindebug.h"
#include "lldir.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>

namespace
{
using MiniDumpWriteDumpFn = BOOL (WINAPI *)(
    HANDLE hProcess,
    DWORD dwPid,
    HANDLE hFile,
    MINIDUMP_TYPE DumpType,
    CONST PMINIDUMP_EXCEPTION_INFORMATION ExceptionParam,
    CONST PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
    CONST PMINIDUMP_CALLBACK_INFORMATION CallbackParam);

MiniDumpWriteDumpFn sMiniDumpWriteDump = nullptr;
HMODULE sDbgHelpModule = nullptr;
LPTOP_LEVEL_EXCEPTION_FILTER sPrevUnhandledFilter = nullptr;
wchar_t sDumpDir[MAX_PATH] = {};
std::atomic_flag sCrashDumpActive = ATOMIC_FLAG_INIT;

class LLMemoryReserve
{
public:
    LLMemoryReserve() = default;
    ~LLMemoryReserve() { release(); }

    void reserve()
    {
        if (mReserve == nullptr)
        {
            mReserve = new unsigned char[kReservationBytes];
        }
    }

    void release()
    {
        delete[] mReserve;
        mReserve = nullptr;
    }

private:
    static constexpr size_t kReservationBytes = 5 * 1024 * 1024;
    unsigned char* mReserve = nullptr;
};

LLMemoryReserve sEmergencyMemoryReserve;

struct DumpRequest
{
    PEXCEPTION_POINTERS exception_ptrs = nullptr;
    DWORD crashing_tid = 0;
    const wchar_t* tag = L"crash";
    bool ok = false;
};

void formatFallbackDumpDir(wchar_t (&dst)[MAX_PATH])
{
    dst[0] = L'\0';
    wchar_t appdata[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 32)
    {
        swprintf_s(dst, MAX_PATH, L"%ls\\BellaFirestorm_x64\\logs", appdata);
    }
    else
    {
        wcscpy_s(dst, MAX_PATH, L".");
    }
}

void writeCrashSummaryFile(const wchar_t* dmp_path, DWORD code, void* addr)
{
    wchar_t txt_path[MAX_PATH] = {};
    swprintf_s(txt_path, MAX_PATH, L"%ls.txt", dmp_path);

    HANDLE hTxt = CreateFileW(txt_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hTxt == INVALID_HANDLE_VALUE)
    {
        return;
    }

    wchar_t mod_path[MAX_PATH] = L"<unknown>";
    uintptr_t mod_base = 0;
    if (addr != nullptr)
    {
        HMODULE hMod = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(addr),
                &hMod) && hMod != nullptr)
        {
            mod_base = reinterpret_cast<uintptr_t>(hMod);
            GetModuleFileNameW(hMod, mod_path, MAX_PATH);
        }
    }

    char mod_utf8[MAX_PATH * 2] = {};
    WideCharToMultiByte(CP_UTF8, 0, mod_path, -1, mod_utf8, static_cast<int>(sizeof(mod_utf8)), nullptr, nullptr);

    char msg[1024] = {};
    const uintptr_t addr_val = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t rva = (mod_base != 0 && addr_val >= mod_base) ? (addr_val - mod_base) : 0;
    const int len = snprintf(
        msg,
        sizeof(msg),
        "PID: %lu\r\nExceptionCode: 0x%08lX\r\nExceptionAddress: 0x%llX\r\nModule: %s\r\nModuleOffset: +0x%llX\r\n",
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned long>(code),
        static_cast<unsigned long long>(addr_val),
        mod_utf8,
        static_cast<unsigned long long>(rva));
    if (len > 0)
    {
        DWORD written = 0;
        WriteFile(hTxt, msg, static_cast<DWORD>(len), &written, nullptr);
    }
    CloseHandle(hTxt);
}

bool writeDumpFileInternal(MINIDUMP_TYPE type,
                           MINIDUMP_EXCEPTION_INFORMATION* ex_info,
                           const wchar_t* tag,
                           DWORD exception_code,
                           void* exception_addr)
{
    if (sMiniDumpWriteDump == nullptr)
    {
        return false;
    }

    if (sDumpDir[0] == L'\0')
    {
        formatFallbackDumpDir(sDumpDir);
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);

    wchar_t dump_path[MAX_PATH] = {};
    swprintf_s(
        dump_path,
        MAX_PATH,
        L"%ls\\Prism_%ls_%04u%02u%02u_%02u%02u%02u_%lu.dmp",
        sDumpDir,
        (tag != nullptr && tag[0] != L'\0') ? tag : L"crash",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned long>(GetCurrentProcessId()));

    HANDLE hFile = CreateFileW(
        dump_path,
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    BOOL ok = sMiniDumpWriteDump(
        GetCurrentProcess(),
        GetCurrentProcessId(),
        hFile,
        type,
        ex_info,
        nullptr,
        nullptr);

    if (!ok && type != MiniDumpNormal)
    {
        SetFilePointer(hFile, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(hFile);
        ok = sMiniDumpWriteDump(
            GetCurrentProcess(),
            GetCurrentProcessId(),
            hFile,
            MiniDumpNormal,
            ex_info,
            nullptr,
            nullptr);
    }

    CloseHandle(hFile);
    writeCrashSummaryFile(dump_path, exception_code, exception_addr);
    return ok != FALSE;
}

DWORD WINAPI dumpWriterThreadProc(LPVOID param)
{
    auto* req = static_cast<DumpRequest*>(param);
    if (!req)
    {
        return 1;
    }

    MINIDUMP_EXCEPTION_INFORMATION mei{};
    MINIDUMP_EXCEPTION_INFORMATION* mei_ptr = nullptr;
    DWORD code = 0;
    void* addr = nullptr;
    if (req->exception_ptrs != nullptr)
    {
        mei.ThreadId = req->crashing_tid;
        mei.ExceptionPointers = req->exception_ptrs;
        mei.ClientPointers = FALSE;
        mei_ptr = &mei;
        if (req->exception_ptrs->ExceptionRecord != nullptr)
        {
            code = req->exception_ptrs->ExceptionRecord->ExceptionCode;
            addr = req->exception_ptrs->ExceptionRecord->ExceptionAddress;
        }
    }

    const MINIDUMP_TYPE rich_type = static_cast<MINIDUMP_TYPE>(
        MiniDumpWithDataSegs
        | MiniDumpWithHandleData
        | MiniDumpWithThreadInfo
        | MiniDumpWithUnloadedModules
        | MiniDumpWithIndirectlyReferencedMemory);

    req->ok = writeDumpFileInternal(rich_type, mei_ptr, req->tag, code, addr);
    return req->ok ? 0u : 1u;
}

void writeDumpOnHelperThread(PEXCEPTION_POINTERS ep, const wchar_t* tag)
{
    sEmergencyMemoryReserve.release();

    DumpRequest req;
    req.exception_ptrs = ep;
    req.crashing_tid = GetCurrentThreadId();
    req.tag = (tag != nullptr) ? tag : L"crash";

    // Run MiniDumpWriteDump on a dedicated thread so stack-overflow crashes still succeed.
    HANDLE hThread = CreateThread(nullptr, 128u * 1024u, &dumpWriterThreadProc, &req, 0, nullptr);
    if (hThread != nullptr)
    {
        WaitForSingleObject(hThread, 15000);
        CloseHandle(hThread);
    }
    else
    {
        dumpWriterThreadProc(&req);
    }
}

LONG WINAPI unhandledExceptionFilter(PEXCEPTION_POINTERS exception_infop)
{
    if (!sCrashDumpActive.test_and_set(std::memory_order_acq_rel))
    {
        writeDumpOnHelperThread(exception_infop, L"crash");
    }

    if (sPrevUnhandledFilter != nullptr)
    {
        return sPrevUnhandledFilter(exception_infop);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void writeSyntheticCrashDump(DWORD code, const wchar_t* tag)
{
    if (sCrashDumpActive.test_and_set(std::memory_order_acq_rel))
    {
        return;
    }

    CONTEXT ctx{};
    RtlCaptureContext(&ctx);

    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = code;
    rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(ctx.Rip);

    EXCEPTION_POINTERS ep{};
    ep.ExceptionRecord = &rec;
    ep.ContextRecord = &ctx;

    writeDumpOnHelperThread(&ep, tag);
}

void invalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t)
{
    writeSyntheticCrashDump(STATUS_INVALID_PARAMETER, L"invalid_param");
    std::abort();
}

void purecallHandler()
{
    writeSyntheticCrashDump(STATUS_NONCONTINUABLE_EXCEPTION, L"purecall");
    std::abort();
}

void terminateHandler()
{
    writeSyntheticCrashDump(STATUS_FATAL_APP_EXIT, L"terminate");
    std::abort();
}
} // namespace

// static
void LLWinDebug::updateDumpDir()
{
    if (gDirUtilp != nullptr)
    {
        std::string logs_dir = gDirUtilp->getExpandedFilename(LL_PATH_LOGS, "");
        while (!logs_dir.empty() && (logs_dir.back() == '\\' || logs_dir.back() == '/'))
        {
            logs_dir.pop_back();
        }
        if (!logs_dir.empty())
        {
            const std::wstring wide = ll_convert_string_to_wide(logs_dir);
            if (!wide.empty() && wide.size() < MAX_PATH)
            {
                wcscpy_s(sDumpDir, MAX_PATH, wide.c_str());
                return;
            }
        }
    }
    formatFallbackDumpDir(sDumpDir);
}

// static
std::string LLWinDebug::getDumpDirUtf8()
{
    if (sDumpDir[0] == L'\0')
    {
        updateDumpDir();
    }
    return ll_convert_wide_to_string(sDumpDir);
}

// static
bool LLWinDebug::isWerLocalDumpsConfigured()
{
    HKEY hKey = nullptr;
    const LONG rc = RegOpenKeyExW(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\Windows Error Reporting\\LocalDumps\\firestorm-bin.exe",
        0,
        KEY_READ | KEY_WOW64_64KEY,
        &hKey);
    if (rc == ERROR_SUCCESS && hKey != nullptr)
    {
        RegCloseKey(hKey);
        return true;
    }
    return false;
}

void LLWinDebug::initSingleton()
{
    static bool sFirstRun = true;
    if (!sFirstRun)
    {
        return;
    }
    sFirstRun = false;

    updateDumpDir();

    // Load dbghelp.dll eagerly so we never load DLLs during a crash.
    if (gDirUtilp != nullptr)
    {
        const std::string local_dll = gDirUtilp->findFile("dbghelp.dll", gDirUtilp->getWorkingDir(), gDirUtilp->getExecutableDir());
        if (!local_dll.empty())
        {
            sDbgHelpModule = LoadLibraryW(ll_convert_string_to_wide(local_dll).c_str());
        }
    }
    if (sDbgHelpModule == nullptr)
    {
        sDbgHelpModule = LoadLibraryW(L"dbghelp.dll");
    }

    if (sDbgHelpModule == nullptr)
    {
        LL_WARNS("AppInit") << "Couldn't load dbghelp.dll; in-process minidumps disabled." << LL_ENDL;
    }
    else
    {
        sMiniDumpWriteDump = reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(sDbgHelpModule, "MiniDumpWriteDump"));
        if (sMiniDumpWriteDump == nullptr)
        {
            FreeLibrary(sDbgHelpModule);
            sDbgHelpModule = nullptr;
        }
    }

    sEmergencyMemoryReserve.reserve();

    // Install last-chance unhandled exception and CRT abort handlers only when not attached to a debugger.
    if (!IsDebuggerPresent())
    {
        sPrevUnhandledFilter = SetUnhandledExceptionFilter(&unhandledExceptionFilter);
        _set_invalid_parameter_handler(&invalidParameterHandler);
        _set_purecall_handler(&purecallHandler);
        std::set_terminate(&terminateHandler);
    }
}

void LLWinDebug::cleanupSingleton()
{
    sEmergencyMemoryReserve.release();
}

// static
void LLWinDebug::generateMinidump(struct _EXCEPTION_POINTERS* exception_infop)
{
    if (exception_infop != nullptr)
    {
        writeDumpOnHelperThread(exception_infop, L"crash");
    }
    else
    {
        writeCurrentStateMinidump("manual");
    }
}

// static
void LLWinDebug::writeCurrentStateMinidump(const char* tag)
{
    wchar_t wtag[32] = L"manual";
    if (tag != nullptr && tag[0] != '\0')
    {
        MultiByteToWideChar(CP_UTF8, 0, tag, -1, wtag, static_cast<int>(sizeof(wtag) / sizeof(wtag[0])));
        wtag[31] = L'\0';
    }

    CONTEXT ctx{};
    RtlCaptureContext(&ctx);

    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = 0xE0000001u;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(ctx.Rip);

    EXCEPTION_POINTERS ep{};
    ep.ExceptionRecord = &rec;
    ep.ContextRecord = &ctx;

    writeDumpOnHelperThread(&ep, wtag);
}
