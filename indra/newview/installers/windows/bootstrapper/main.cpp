#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl.h>
#include <WebView2.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shlwapi.lib")

#define IDI_APP_ICON 101
#define IDR_INSTALLER_HTML 102
#define WM_INSTALL_PROGRESS (WM_APP + 1)
#define WM_INSTALL_DONE     (WM_APP + 2)
#define WM_WEBVIEW_FAILED   (WM_APP + 3)

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace
{
    constexpr char kFooterMagic[8] = { 'P','R','I','S','M','0','0','1' };

    HWND g_hwnd = nullptr;
    ComPtr<ICoreWebView2Controller> g_controller;
    ComPtr<ICoreWebView2> g_webview;

    std::mutex g_installMutex;
    std::thread g_installThread;
    HANDLE g_activeJob = nullptr;
    std::wstring g_activePayloadPath;
    std::atomic<bool> g_installing{ false };
    std::atomic<bool> g_cancelRequested{ false };
    bool g_fallbackToInno = false;

    std::wstring utf8ToWide(const std::string& s)
    {
        if (s.empty()) return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        std::wstring out(len, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), len);
        return out;
    }

    std::wstring jsonEscape(const std::wstring& s)
    {
        std::wstring out;
        out.reserve(s.size() + 16);
        for (wchar_t c : s)
        {
            if (c == L'\\') out += L"\\\\";
            else if (c == L'"') out += L"\\\"";
            else if (c == L'\n') out += L"\\n";
            else if (c == L'\r') out += L"\\r";
            else out.push_back(c);
        }
        return out;
    }

    std::wstring extractJsonString(const std::wstring& json, const std::wstring& key)
    {
        std::wstring needle = L"\"" + key + L"\":\"";
        size_t pos = json.find(needle);
        if (pos == std::wstring::npos) return {};
        pos += needle.size();
        std::wstring out;
        while (pos < json.size())
        {
            wchar_t c = json[pos++];
            if (c == L'\\' && pos < json.size())
            {
                wchar_t n = json[pos++];
                if (n == L'\\' || n == L'"' || n == L'/') out.push_back(n);
                else if (n == L'n') out.push_back(L'\n');
                else out.push_back(n);
            }
            else if (c == L'"')
            {
                break;
            }
            else
            {
                out.push_back(c);
            }
        }
        return out;
    }

    std::wstring getDefaultInstallDir()
    {
        wchar_t* path = nullptr;
        std::wstring dir = L"C:\\Prism";
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)))
        {
            dir = std::wstring(path) + L"\\Programs\\Prism";
            CoTaskMemFree(path);
        }
        return dir;
    }

    std::wstring getFreeSpaceText(const std::wstring& dir)
    {
        std::wstring root = (dir.size() >= 3 && dir[1] == L':') ? dir.substr(0, 3) : L"C:\\";
        ULARGE_INTEGER freeBytes = {};
        if (GetDiskFreeSpaceExW(root.c_str(), &freeBytes, nullptr, nullptr))
        {
            double gb = (double)freeBytes.QuadPart / (1024.0 * 1024.0 * 1024.0);
            wchar_t buf[64];
            swprintf_s(buf, L"%.1f GB available", gb);
            return buf;
        }
        return L"Available";
    }

    // Authenticode-aware footer lookup:
    // If Setup.exe is Authenticode-signed, the PKCS#7 certificate table is appended at
    // OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY].VirtualAddress (raw file offset),
    // preceded by 0..7 zero alignment bytes. Scanning backwards from that boundary (or EOF if unsigned)
    // locates the PRISM001 footer reliably whether unsigned, single-signed, or dual-signed.
    bool locateEmbeddedPayload(std::ifstream& ifs, uint64_t totalSize, uint64_t& outOffset, uint64_t& outSize)
    {
        if (totalSize < 64) return false;

        uint64_t searchEnd = totalSize;
        uint64_t minPayloadOffset = 0;

        IMAGE_DOS_HEADER dos = {};
        ifs.seekg(0, std::ios::beg);
        ifs.read(reinterpret_cast<char*>(&dos), sizeof(dos));
        if (ifs && dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew > 0 &&
            (uint64_t)dos.e_lfanew + sizeof(IMAGE_NT_HEADERS64) <= totalSize)
        {
            IMAGE_NT_HEADERS64 nt = {};
            ifs.seekg(dos.e_lfanew, std::ios::beg);
            ifs.read(reinterpret_cast<char*>(&nt), sizeof(nt));
            if (ifs && nt.Signature == IMAGE_NT_SIGNATURE)
            {
                if (nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
                    nt.OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_SECURITY)
                {
                    const IMAGE_DATA_DIRECTORY& sec = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY];
                    if (sec.VirtualAddress != 0 && sec.Size != 0 && (uint64_t)sec.VirtualAddress <= totalSize)
                    {
                        searchEnd = sec.VirtualAddress;
                    }
                }

                const uint64_t secTableOff = (uint64_t)dos.e_lfanew + sizeof(DWORD) +
                    sizeof(IMAGE_FILE_HEADER) + nt.FileHeader.SizeOfOptionalHeader;
                const uint16_t numSections = nt.FileHeader.NumberOfSections;
                if (numSections > 0 && secTableOff + (uint64_t)numSections * sizeof(IMAGE_SECTION_HEADER) <= totalSize)
                {
                    ifs.seekg((std::streamoff)secTableOff, std::ios::beg);
                    for (uint16_t i = 0; i < numSections; ++i)
                    {
                        IMAGE_SECTION_HEADER sh = {};
                        ifs.read(reinterpret_cast<char*>(&sh), sizeof(sh));
                        if (!ifs) break;
                        const uint64_t secEnd = (uint64_t)sh.PointerToRawData + (uint64_t)sh.SizeOfRawData;
                        if (secEnd > minPayloadOffset) minPayloadOffset = secEnd;
                    }
                }
            }
        }

        if (searchEnd < 16) return false;

        const uint64_t windowSize = (searchEnd >= 32) ? 32 : searchEnd;
        const uint64_t windowStart = searchEnd - windowSize;
        std::vector<char> tail((size_t)windowSize);
        ifs.seekg((std::streamoff)windowStart, std::ios::beg);
        ifs.read(tail.data(), (std::streamsize)windowSize);
        if (!ifs) return false;

        for (int64_t pos = (int64_t)windowSize - 8; pos >= 8; --pos)
        {
            if (std::memcmp(tail.data() + pos, kFooterMagic, 8) == 0)
            {
                uint64_t payloadOffset = 0;
                std::memcpy(&payloadOffset, tail.data() + pos - 8, 8);
                const uint64_t footerStart = windowStart + (uint64_t)pos - 8;
                if (payloadOffset >= minPayloadOffset && payloadOffset + 2 <= footerStart)
                {
                    char mz[2] = {};
                    ifs.seekg((std::streamoff)payloadOffset, std::ios::beg);
                    ifs.read(mz, 2);
                    if (ifs && mz[0] == 'M' && mz[1] == 'Z')
                    {
                        outOffset = payloadOffset;
                        outSize = footerStart - payloadOffset;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    bool extractEmbeddedPayload(std::wstring& outPath)
    {
        wchar_t selfPath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, selfPath, MAX_PATH) == 0) return false;

        std::ifstream ifs(selfPath, std::ios::binary | std::ios::ate);
        if (!ifs) return false;
        const int64_t totalSize = ifs.tellg();
        if (totalSize < 64) return false;

        uint64_t payloadOffset = 0;
        uint64_t payloadSize = 0;
        if (!locateEmbeddedPayload(ifs, (uint64_t)totalSize, payloadOffset, payloadSize))
        {
            return false;
        }

        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        outPath = std::wstring(tempDir) + L"PrismSetupPayload_" + std::to_wstring(GetCurrentProcessId()) + L".exe";

        std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;

        ifs.seekg((std::streamoff)payloadOffset, std::ios::beg);
        std::vector<char> buf(1024 * 1024);
        uint64_t remaining = payloadSize;
        while (remaining > 0)
        {
            if (g_cancelRequested.load())
            {
                ofs.close();
                DeleteFileW(outPath.c_str());
                return false;
            }
            const size_t chunk = (size_t)(remaining < buf.size() ? remaining : buf.size());
            ifs.read(buf.data(), (std::streamsize)chunk);
            ofs.write(buf.data(), (std::streamsize)chunk);
            remaining -= chunk;
        }
        ofs.close();
        if (!ofs.good())
        {
            DeleteFileW(outPath.c_str());
            return false;
        }
        return true;
    }

    HANDLE createKillOnCloseJob()
    {
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job)
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        }
        return job;
    }

    int runEmbeddedInno(const std::wstring& cmdArgs)
    {
        std::wstring payloadPath;
        if (!extractEmbeddedPayload(payloadPath)) return 2;

        std::wstring cmd = L"\"" + payloadPath + L"\"";
        if (!cmdArgs.empty())
        {
            cmd += L" " + cmdArgs;
        }
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');

        HANDLE job = createKillOnCloseJob();
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
            job ? CREATE_SUSPENDED : 0, nullptr, nullptr, &si, &pi))
        {
            if (job) CloseHandle(job);
            DeleteFileW(payloadPath.c_str());
            return 3;
        }
        if (job)
        {
            AssignProcessToJobObject(job, pi.hProcess);
            ResumeThread(pi.hThread);
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exitCode = 0;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (job) CloseHandle(job);
        DeleteFileW(payloadPath.c_str());
        return (int)exitCode;
    }

    void cancelAndCleanupInstall()
    {
        g_cancelRequested.store(true);
        {
            std::lock_guard<std::mutex> lock(g_installMutex);
            if (g_activeJob)
            {
                TerminateJobObject(g_activeJob, 1);
            }
        }
        if (g_installThread.joinable())
        {
            g_installThread.join();
        }
        std::wstring leftoverPath;
        {
            std::lock_guard<std::mutex> lock(g_installMutex);
            leftoverPath.swap(g_activePayloadPath);
        }
        if (!leftoverPath.empty())
        {
            DeleteFileW(leftoverPath.c_str());
        }
    }

    std::wstring loadHtmlResource()
    {
        HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_INSTALLER_HTML), RT_RCDATA);
        if (!res) return L"<h1>Missing UI Resource</h1>";
        HGLOBAL hMem = LoadResource(nullptr, res);
        DWORD sz = SizeofResource(nullptr, res);
        const char* data = static_cast<const char*>(LockResource(hMem));
        return utf8ToWide(std::string(data, sz));
    }

    void runScript(const std::wstring& js)
    {
        if (g_webview)
        {
            g_webview->ExecuteScript(js.c_str(), nullptr);
        }
    }

    void handleWebMessage(const std::wstring& msg)
    {
        const std::wstring cmd = extractJsonString(msg, L"cmd");
        if (cmd == L"drag")
        {
            ReleaseCapture();
            SendMessageW(g_hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        }
        else if (cmd == L"minimize")
        {
            ShowWindow(g_hwnd, SW_MINIMIZE);
        }
        else if (cmd == L"close")
        {
            DestroyWindow(g_hwnd);
        }
        else if (cmd == L"ready")
        {
            const bool avx2 = IsProcessorFeaturePresent(40) != FALSE;
            const std::wstring defDir = getDefaultInstallDir();
            const std::wstring freeGb = getFreeSpaceText(defDir);
            std::wstring js = L"window.onHostInit({avx2:" + std::wstring(avx2 ? L"true" : L"false") +
                L",defaultDir:\"" + jsonEscape(defDir) + L"\",freeGb:\"" + jsonEscape(freeGb) + L"\"});";
            runScript(js);
        }
        else if (cmd == L"browse")
        {
            ComPtr<IFileOpenDialog> dlg;
            if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dlg))))
            {
                DWORD opts = 0;
                dlg->GetOptions(&opts);
                dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
                if (SUCCEEDED(dlg->Show(g_hwnd)))
                {
                    ComPtr<IShellItem> item;
                    if (SUCCEEDED(dlg->GetResult(&item)))
                    {
                        PWSTR pszPath = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)))
                        {
                            std::wstring chosen(pszPath);
                            CoTaskMemFree(pszPath);
                            std::wstring js = L"window.onBrowseResult({dir:\"" + jsonEscape(chosen) +
                                L"\",freeGb:\"" + jsonEscape(getFreeSpaceText(chosen)) + L"\"});";
                            runScript(js);
                        }
                    }
                }
            }
        }
        else if (cmd == L"install")
        {
            if (g_installing.exchange(true)) return;
            if (g_installThread.joinable()) g_installThread.join();
            g_cancelRequested.store(false);

            std::wstring dir = extractJsonString(msg, L"dir");
            std::wstring lang = extractJsonString(msg, L"lang");
            std::wstring tasks = extractJsonString(msg, L"tasks");

            g_installThread = std::thread([dir, lang, tasks]() {
                auto postProgress = [](int pct, const wchar_t* text) {
                    if (!g_cancelRequested.load() && IsWindow(g_hwnd))
                    {
                        PostMessageW(g_hwnd, WM_INSTALL_PROGRESS, pct, (LPARAM)new std::wstring(text));
                    }
                };

                postProgress(12, L"Extracting installer package...");
                std::wstring payloadPath;
                if (!extractEmbeddedPayload(payloadPath))
                {
                    g_installing.store(false);
                    if (!g_cancelRequested.load() && IsWindow(g_hwnd))
                    {
                        PostMessageW(g_hwnd, WM_INSTALL_DONE, 2, 0);
                    }
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(g_installMutex);
                    g_activePayloadPath = payloadPath;
                }

                postProgress(28, L"Installing Prism files...");
                std::wstring args = L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /CLOSEAPPLICATIONS /DIR=\"" + dir + L"\"";
                if (!lang.empty()) args += L" /LANG=" + lang;
                args += L" /TASKS=\"" + tasks + L"\"";

                std::wstring fullCmd = L"\"" + payloadPath + L"\" " + args;
                std::vector<wchar_t> cmdBuf(fullCmd.begin(), fullCmd.end());
                cmdBuf.push_back(L'\0');

                HANDLE job = createKillOnCloseJob();
                STARTUPINFOW si = { sizeof(si) };
                PROCESS_INFORMATION pi = {};
                if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                    job ? CREATE_SUSPENDED : 0, nullptr, nullptr, &si, &pi))
                {
                    if (job) CloseHandle(job);
                    DeleteFileW(payloadPath.c_str());
                    {
                        std::lock_guard<std::mutex> lock(g_installMutex);
                        g_activePayloadPath.clear();
                    }
                    g_installing.store(false);
                    if (!g_cancelRequested.load() && IsWindow(g_hwnd))
                    {
                        PostMessageW(g_hwnd, WM_INSTALL_DONE, 3, 0);
                    }
                    return;
                }

                if (job)
                {
                    AssignProcessToJobObject(job, pi.hProcess);
                    {
                        std::lock_guard<std::mutex> lock(g_installMutex);
                        g_activeJob = job;
                    }
                    ResumeThread(pi.hThread);
                }

                int pct = 32;
                while (WaitForSingleObject(pi.hProcess, 400) == WAIT_TIMEOUT)
                {
                    if (g_cancelRequested.load())
                    {
                        if (job) TerminateJobObject(job, 1);
                        else TerminateProcess(pi.hProcess, 1);
                        WaitForSingleObject(pi.hProcess, 5000);
                        break;
                    }
                    if (pct < 92) pct += 4;
                    const wchar_t* lbl = (pct < 60) ? L"Extracting Prism viewer binaries..." :
                                         (pct < 82) ? L"Installing shaders & skins..." :
                                                      L"Finalizing shortcuts & handlers...";
                    postProgress(pct, lbl);
                }

                DWORD exitCode = 0;
                GetExitCodeProcess(pi.hProcess, &exitCode);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                {
                    std::lock_guard<std::mutex> lock(g_installMutex);
                    g_activeJob = nullptr;
                }
                if (job) CloseHandle(job);

                // Retry DeleteFile briefly in case child process handle release lags a few ms
                for (int attempt = 0; attempt < 10; ++attempt)
                {
                    if (DeleteFileW(payloadPath.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND)
                    {
                        break;
                    }
                    Sleep(100);
                }
                {
                    std::lock_guard<std::mutex> lock(g_installMutex);
                    g_activePayloadPath.clear();
                }

                g_installing.store(false);
                if (!g_cancelRequested.load() && IsWindow(g_hwnd))
                {
                    postProgress(100, L"Complete!");
                    PostMessageW(g_hwnd, WM_INSTALL_DONE, (WPARAM)exitCode, 0);
                }
            });
        }
        else if (cmd == L"launch")
        {
            std::wstring dir = extractJsonString(msg, L"dir");
            std::wstring lang = extractJsonString(msg, L"lang");
            std::wstring exe = dir + L"\\firestorm-bin.exe";
            std::wstring params = (!lang.empty() && lang != L"en") ? (L"--set InstallLanguage " + lang) : L"";
            ShellExecuteW(nullptr, L"open", exe.c_str(), params.c_str(), dir.c_str(), SW_SHOWNORMAL);
            DestroyWindow(g_hwnd);
        }
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_SIZE:
            if (g_controller)
            {
                RECT r;
                GetClientRect(hwnd, &r);
                g_controller->put_Bounds(r);
            }
            return 0;
        case WM_INSTALL_PROGRESS:
        {
            std::wstring* label = reinterpret_cast<std::wstring*>(lParam);
            if (label)
            {
                runScript(L"window.onInstallProgress(" + std::to_wstring((int)wParam) + L",\"" + jsonEscape(*label) + L"\");");
                delete label;
            }
            return 0;
        }
        case WM_INSTALL_DONE:
            runScript(L"window.onInstallComplete(" + std::to_wstring((int)wParam) + L");");
            return 0;
        case WM_WEBVIEW_FAILED:
            g_fallbackToInno = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            cancelAndCleanupInstall();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int)
{
    std::wstring cmdLine = lpCmdLine ? lpCmdLine : L"";
    if (cmdLine.find(L"/VERYSILENT") != std::wstring::npos ||
        cmdLine.find(L"/verysilent") != std::wstring::npos ||
        cmdLine.find(L"/SILENT") != std::wstring::npos ||
        cmdLine.find(L"/silent") != std::wstring::npos)
    {
        return runEmbeddedInno(cmdLine);
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(11, 18, 25));
    wc.lpszClassName = L"PrismSetupWindow";
    RegisterClassExW(&wc);

    const UINT dpi = GetDpiForSystem();
    const int w = MulDiv(780, dpi, 96);
    const int h = MulDiv(540, dpi, 96);
    const int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    g_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Prism Setup",
        WS_POPUP | WS_MINIMIZEBOX | WS_VISIBLE,
        x, y, w, h, nullptr, nullptr, hInst, nullptr);

    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    DWORD corner = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(g_hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));

    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring udf = std::wstring(tempDir) + L"PrismSetupWebView2";

    HRESULT envHr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, udf.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT
            {
                if (FAILED(hr) || !env)
                {
                    if (IsWindow(g_hwnd)) PostMessageW(g_hwnd, WM_WEBVIEW_FAILED, 0, 0);
                    return hr;
                }
                HRESULT ctrlHr = env->CreateCoreWebView2Controller(
                    g_hwnd,
                    Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT hr2, ICoreWebView2Controller* ctrl) -> HRESULT
                        {
                            if (FAILED(hr2) || !ctrl)
                            {
                                if (IsWindow(g_hwnd)) PostMessageW(g_hwnd, WM_WEBVIEW_FAILED, 0, 0);
                                return hr2;
                            }
                            g_controller = ctrl;
                            g_controller->get_CoreWebView2(&g_webview);

                            ComPtr<ICoreWebView2Settings> settings;
                            g_webview->get_Settings(&settings);
                            if (settings)
                            {
                                settings->put_AreDefaultContextMenusEnabled(FALSE);
                                settings->put_AreDevToolsEnabled(FALSE);
                                settings->put_IsStatusBarEnabled(FALSE);
                            }

                            RECT bounds;
                            GetClientRect(g_hwnd, &bounds);
                            g_controller->put_Bounds(bounds);

                            g_webview->add_WebMessageReceived(
                                Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT
                                    {
                                        PWSTR msg = nullptr;
                                        if (SUCCEEDED(args->TryGetWebMessageAsString(&msg)) && msg)
                                        {
                                            handleWebMessage(msg);
                                            CoTaskMemFree(msg);
                                        }
                                        return S_OK;
                                    }).Get(),
                                nullptr);

                            g_webview->NavigateToString(loadHtmlResource().c_str());
                            return S_OK;
                        }).Get());
                if (FAILED(ctrlHr) && IsWindow(g_hwnd))
                {
                    PostMessageW(g_hwnd, WM_WEBVIEW_FAILED, 0, 0);
                }
                return ctrlHr;
            }).Get());

    if (FAILED(envHr))
    {
        // WebView2 runtime not installed or unavailable: fall back cleanly to Inno Setup wizard
        g_fallbackToInno = true;
        DestroyWindow(g_hwnd);
    }

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0))
    {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    cancelAndCleanupInstall();
    g_webview.Reset();
    g_controller.Reset();
    CoUninitialize();

    if (g_fallbackToInno)
    {
        return runEmbeddedInno(cmdLine);
    }
    return 0;
}
