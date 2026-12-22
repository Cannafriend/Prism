#include "webview2_moap_host.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#pragma warning(push, 3)
#pragma warning(disable : 4265 4458 4996 5205)

#include <windows.h>
#include <unknwn.h>
#include <objidl.h>
#include <shlwapi.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <GL/gl.h>
#include <DispatcherQueue.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <windows.ui.composition.interop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <wrl/client.h>
#include <wrl/event.h>
#include "WebView2.h"
#include "WebView2EnvironmentOptions.h"

#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace
{
// WGL_NV_DX_interop2 + OpenGL FBO typedefs
using PFNWGLDXOPENDEVICENVPROC = HANDLE(WINAPI*)(void* dxDevice);
using PFNWGLDXCLOSEDEVICENVPROC = BOOL(WINAPI*)(HANDLE hDevice);
using PFNWGLDXREGISTEROBJECTNVPROC = HANDLE(WINAPI*)(HANDLE hDevice, void* dxObject, GLuint name, GLenum type, GLenum access);
using PFNWGLDXUNREGISTEROBJECTNVPROC = BOOL(WINAPI*)(HANDLE hDevice, HANDLE hObject);
using PFNWGLDXLOCKOBJECTSNVPROC = BOOL(WINAPI*)(HANDLE hDevice, GLint count, HANDLE* hObjects);
using PFNWGLDXUNLOCKOBJECTSNVPROC = BOOL(WINAPI*)(HANDLE hDevice, GLint count, HANDLE* hObjects);

using PFNGLGENFRAMEBUFFERSPROC = void(APIENTRY*)(GLsizei, GLuint*);
using PFNGLDELETEFRAMEBUFFERSPROC = void(APIENTRY*)(GLsizei, const GLuint*);
using PFNGLBINDFRAMEBUFFERPROC = void(APIENTRY*)(GLenum, GLuint);
using PFNGLFRAMEBUFFERTEXTURE2DPROC = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
using PFNGLCHECKFRAMEBUFFERSTATUSPROC = GLenum(APIENTRY*)(GLenum);
using PFNGLBLITFRAMEBUFFERPROC = void(APIENTRY*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);

constexpr GLenum kGLFramebuffer = 0x8D40;
constexpr GLenum kGLReadFramebuffer = 0x8CA8;
constexpr GLenum kGLDrawFramebuffer = 0x8CA9;
constexpr GLenum kGLColorAttachment0 = 0x8CE0;
constexpr GLenum kGLFramebufferComplete = 0x8CD5;
constexpr GLenum kGLBgraFormat = 0x80E1;
constexpr GLenum kWglAccessReadOnlyNV = 0x0000;
constexpr UINT WM_WV2_DRAIN_TASKS = WM_APP + 0x42;

std::wstring utf8ToWide(const std::string& s)
{
    if (s.empty())
    {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0)
    {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string wideToUtf8(const wchar_t* ws)
{
    if (!ws || !*ws)
    {
        return {};
    }
    const int len = static_cast<int>(wcslen(ws));
    const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, len, out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring escapeJsonWide(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s)
    {
        switch (c)
        {
        case L'\"': out += L"\\\""; break;
        case L'\\': out += L"\\\\"; break;
        case L'\b': out += L"\\b"; break;
        case L'\f': out += L"\\f"; break;
        case L'\n': out += L"\\n"; break;
        case L'\r': out += L"\\r"; break;
        case L'\t': out += L"\\t"; break;
        default:
            if (c < 0x20)
            {
                wchar_t buf[8];
                swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
                out += buf;
            }
            else
            {
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}

// Minimal COM implementation of ICoreWebView2EnvironmentOptions so we can pass Chromium
// autoplay & unthrottled offscreen flags without external header/version dependencies.
class MinimalEnvOptions final : public ICoreWebView2EnvironmentOptions
{
public:
    explicit MinimalEnvOptions(std::wstring args)
        : mArgs(std::move(args))
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2EnvironmentOptions)
        {
            *ppvObject = static_cast<ICoreWebView2EnvironmentOptions*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return static_cast<ULONG>(++mRefCount);
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG c = static_cast<ULONG>(--mRefCount);
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* value) override
    {
        if (!value) return E_POINTER;
        const size_t bytes = (mArgs.size() + 1) * sizeof(wchar_t);
        auto* copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
        if (!copy) return E_OUTOFMEMORY;
        memcpy(copy, mArgs.c_str(), bytes);
        *value = copy;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR value) override
    {
        mArgs = value ? value : L"";
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* value) override
    {
        if (!value) return E_POINTER;
        *value = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* value) override
    {
        if (!value) return E_POINTER;
        const wchar_t kVer[] = CORE_WEBVIEW_TARGET_PRODUCT_VERSION;
        const size_t bytes = sizeof(kVer);
        auto* copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
        if (!copy) return E_OUTOFMEMORY;
        memcpy(copy, kVer, bytes);
        *value = copy;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* allow) override
    {
        if (!allow) return E_POINTER;
        *allow = FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return S_OK; }

private:
    std::atomic<ULONG> mRefCount{ 1 };
    std::wstring mArgs;
};

struct GLInteropContext
{
    PFNWGLDXOPENDEVICENVPROC openDevice = nullptr;
    PFNWGLDXCLOSEDEVICENVPROC closeDevice = nullptr;
    PFNWGLDXREGISTEROBJECTNVPROC registerObject = nullptr;
    PFNWGLDXUNREGISTEROBJECTNVPROC unregisterObject = nullptr;
    PFNWGLDXLOCKOBJECTSNVPROC lockObjects = nullptr;
    PFNWGLDXUNLOCKOBJECTSNVPROC unlockObjects = nullptr;

    PFNGLGENFRAMEBUFFERSPROC genFramebuffers = nullptr;
    PFNGLDELETEFRAMEBUFFERSPROC deleteFramebuffers = nullptr;
    PFNGLBINDFRAMEBUFFERPROC bindFramebuffer = nullptr;
    PFNGLFRAMEBUFFERTEXTURE2DPROC framebufferTexture2D = nullptr;
    PFNGLCHECKFRAMEBUFFERSTATUSPROC checkFramebufferStatus = nullptr;
    PFNGLBLITFRAMEBUFFERPROC blitFramebuffer = nullptr;

    bool procsChecked = false;
    bool available = false;
    HANDLE hDXDevice = nullptr;
    ID3D11Device* boundD3DDevice = nullptr;
    GLuint readFbo = 0;
    GLuint drawFbo = 0;

    bool ensureInit(ID3D11Device* d3dDevice)
    {
        if (!d3dDevice) return false;

        if (!procsChecked)
        {
            procsChecked = true;
            openDevice = reinterpret_cast<PFNWGLDXOPENDEVICENVPROC>(wglGetProcAddress("wglDXOpenDeviceNV"));
            closeDevice = reinterpret_cast<PFNWGLDXCLOSEDEVICENVPROC>(wglGetProcAddress("wglDXCloseDeviceNV"));
            registerObject = reinterpret_cast<PFNWGLDXREGISTEROBJECTNVPROC>(wglGetProcAddress("wglDXRegisterObjectNV"));
            unregisterObject = reinterpret_cast<PFNWGLDXUNREGISTEROBJECTNVPROC>(wglGetProcAddress("wglDXUnregisterObjectNV"));
            lockObjects = reinterpret_cast<PFNWGLDXLOCKOBJECTSNVPROC>(wglGetProcAddress("wglDXLockObjectsNV"));
            unlockObjects = reinterpret_cast<PFNWGLDXUNLOCKOBJECTSNVPROC>(wglGetProcAddress("wglDXUnlockObjectsNV"));

            genFramebuffers = reinterpret_cast<PFNGLGENFRAMEBUFFERSPROC>(wglGetProcAddress("glGenFramebuffers"));
            deleteFramebuffers = reinterpret_cast<PFNGLDELETEFRAMEBUFFERSPROC>(wglGetProcAddress("glDeleteFramebuffers"));
            bindFramebuffer = reinterpret_cast<PFNGLBINDFRAMEBUFFERPROC>(wglGetProcAddress("glBindFramebuffer"));
            framebufferTexture2D = reinterpret_cast<PFNGLFRAMEBUFFERTEXTURE2DPROC>(wglGetProcAddress("glFramebufferTexture2D"));
            checkFramebufferStatus = reinterpret_cast<PFNGLCHECKFRAMEBUFFERSTATUSPROC>(wglGetProcAddress("glCheckFramebufferStatus"));
            blitFramebuffer = reinterpret_cast<PFNGLBLITFRAMEBUFFERPROC>(wglGetProcAddress("glBlitFramebuffer"));

            available = openDevice && closeDevice && registerObject && unregisterObject &&
                        lockObjects && unlockObjects && genFramebuffers && deleteFramebuffers &&
                        bindFramebuffer && framebufferTexture2D && checkFramebufferStatus && blitFramebuffer;
        }

        if (!available) return false;

        if (!hDXDevice || boundD3DDevice != d3dDevice)
        {
            if (hDXDevice)
            {
                closeDevice(hDXDevice);
                hDXDevice = nullptr;
            }
            hDXDevice = openDevice(d3dDevice);
            boundD3DDevice = d3dDevice;
            if (!hDXDevice)
            {
                available = false;
                return false;
            }
        }

        if (readFbo == 0)
        {
            GLuint fbos[2]{ 0, 0 };
            genFramebuffers(2, fbos);
            readFbo = fbos[0];
            drawFbo = fbos[1];
        }
        return true;
    }
};

GLInteropContext& getGLInterop()
{
    static GLInteropContext sCtx;
    return sCtx;
}

std::mutex& getCacheDirMutex()
{
    static std::mutex sMtx;
    return sMtx;
}

std::wstring& getConfiguredCacheDir()
{
    static std::wstring sDir;
    return sDir;
}

std::string mapSystemCursorToViewerName(UINT32 sysCursorId)
{
    // Standard Win32 OCR_* / IDC_* resource IDs exposed by WebView2 SystemCursorId
    switch (sysCursorId)
    {
    case 32649: // OCR_HAND
        return "hand";
    case 32513: // OCR_IBEAM
        return "ibeam";
    case 32514: // OCR_WAIT
        return "wait";
    case 32650: // OCR_APPSTARTING
        return "appstarting";
    case 32648: // OCR_NO
        return "no";
    case 32644: // OCR_SIZEWE
        return "sizewe";
    case 32645: // OCR_SIZENS
        return "sizens";
    case 32642: // OCR_SIZENWSE
        return "sizenwse";
    case 32643: // OCR_SIZENESW
        return "sizenesw";
    case 32646: // OCR_SIZEALL
        return "sizeall";
    case 32515: // OCR_CROSS
        return "cross";
    default:
        return "arrow";
    }
}

void mapWinKeyToDom(uint32_t vk, std::wstring& outKey, std::wstring& outCode)
{
    switch (vk)
    {
    case VK_BACK:   outKey = L"Backspace";  outCode = L"Backspace";  return;
    case VK_TAB:    outKey = L"Tab";        outCode = L"Tab";        return;
    case VK_RETURN: outKey = L"Enter";      outCode = L"Enter";      return;
    case VK_ESCAPE: outKey = L"Escape";     outCode = L"Escape";     return;
    case VK_SPACE:  outKey = L" ";          outCode = L"Space";      return;
    case VK_PRIOR:  outKey = L"PageUp";     outCode = L"PageUp";     return;
    case VK_NEXT:   outKey = L"PageDown";   outCode = L"PageDown";   return;
    case VK_END:    outKey = L"End";        outCode = L"End";        return;
    case VK_HOME:   outKey = L"Home";       outCode = L"Home";       return;
    case VK_LEFT:   outKey = L"ArrowLeft";  outCode = L"ArrowLeft";  return;
    case VK_UP:     outKey = L"ArrowUp";    outCode = L"ArrowUp";    return;
    case VK_RIGHT:  outKey = L"ArrowRight"; outCode = L"ArrowRight"; return;
    case VK_DOWN:   outKey = L"ArrowDown";  outCode = L"ArrowDown";  return;
    case VK_DELETE: outKey = L"Delete";     outCode = L"Delete";     return;
    case VK_SHIFT:  outKey = L"Shift";      outCode = L"ShiftLeft";  return;
    case VK_CONTROL:outKey = L"Control";    outCode = L"ControlLeft";return;
    case VK_MENU:   outKey = L"Alt";        outCode = L"AltLeft";    return;
    default:
        if (vk >= 'A' && vk <= 'Z')
        {
            outKey = std::wstring(1, static_cast<wchar_t>(vk + 32));
            outCode = L"Key" + std::wstring(1, static_cast<wchar_t>(vk));
            return;
        }
        if (vk >= '0' && vk <= '9')
        {
            outKey = std::wstring(1, static_cast<wchar_t>(vk));
            outCode = L"Digit" + std::wstring(1, static_cast<wchar_t>(vk));
            return;
        }
        outKey = L"Unidentified";
        outCode = L"";
        return;
    }
}

// Per-WebView injected spatial audio volume controller so 3D distance attenuation
// and the viewer Master/Media volume sliders scale HTML5 <video>/<audio>, detached
// new Audio() instances, cross-origin <iframe> embeds, and Web Audio API AudioContexts
// smoothly per prim without affecting other MOAP prims.
const wchar_t* kSpatialVolumeInitScript = LR"JS(
(function() {
    if (window.__prismAudioHooked) return;
    window.__prismAudioHooked = true;
    const initV = (typeof window.__prismInitVol === 'number') ? window.__prismInitVol : 1.0;
    window.__prismVol = Math.max(0, Math.min(1, initV));

    const tracked = new Set();
    const origDesc = Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype, 'volume');
    const rawGet = (origDesc && origDesc.get) ? origDesc.get : null;
    const rawSet = (origDesc && origDesc.set) ? origDesc.set : null;

    function syncEl(el) {
        if (!el || !rawGet || !rawSet || el.__prismSyncing) return;
        try {
            el.__prismSyncing = true;
            const pageVol = (typeof el.__prismPageVol === 'number') ? el.__prismPageVol : rawGet.call(el);
            el.__prismPageVol = Math.max(0, Math.min(1, Number(pageVol) || 0));
            rawSet.call(el, Math.max(0, Math.min(1, el.__prismPageVol * window.__prismVol)));
        } catch (e) {
        } finally {
            el.__prismSyncing = false;
        }
    }

    if (rawGet && rawSet) {
        Object.defineProperty(HTMLMediaElement.prototype, 'volume', {
            configurable: true,
            enumerable: true,
            get: function() {
                return (typeof this.__prismPageVol === 'number') ? this.__prismPageVol : rawGet.call(this);
            },
            set: function(v) {
                const clamped = Math.max(0, Math.min(1, Number(v) || 0));
                this.__prismPageVol = clamped;
                tracked.add(this);
                try {
                    this.__prismSyncing = true;
                    rawSet.call(this, Math.max(0, Math.min(1, clamped * window.__prismVol)));
                } finally {
                    this.__prismSyncing = false;
                }
            }
        });
    }

    const origPlay = HTMLMediaElement.prototype.play;
    if (origPlay) {
        HTMLMediaElement.prototype.play = function() {
            tracked.add(this);
            syncEl(this);
            return origPlay.apply(this, arguments);
        };
    }

    const origLoad = HTMLMediaElement.prototype.load;
    if (origLoad) {
        HTMLMediaElement.prototype.load = function() {
            tracked.add(this);
            syncEl(this);
            return origLoad.apply(this, arguments);
        };
    }

    if (typeof window.Audio === 'function') {
        const OrigAudio = window.Audio;
        const WrappedAudio = function(src) {
            const el = (arguments.length > 0) ? new OrigAudio(src) : new OrigAudio();
            tracked.add(el);
            syncEl(el);
            return el;
        };
        WrappedAudio.prototype = OrigAudio.prototype;
        try { Object.setPrototypeOf(WrappedAudio, OrigAudio); } catch (e) {}
        window.Audio = WrappedAudio;
    }

    function onMediaEvt(e) {
        const t = e && e.target;
        if (t && (t instanceof HTMLMediaElement)) {
            tracked.add(t);
            if (!t.__prismSyncing) syncEl(t);
        }
    }
    document.addEventListener('play', onMediaEvt, true);
    document.addEventListener('playing', onMediaEvt, true);
    document.addEventListener('loadedmetadata', onMediaEvt, true);
    document.addEventListener('volumechange', onMediaEvt, true);

    // Web Audio API (AudioContext / webkitAudioContext / BaseAudioContext) master GainNode hook
    const trackedContexts = new Set();
    const AudioNodeProto = window.AudioNode && window.AudioNode.prototype;
    if (AudioNodeProto && AudioNodeProto.connect) {
        const origConnect = AudioNodeProto.connect;
        function ensureMasterGain(ctx) {
            if (!ctx || !ctx.createGain || !ctx.destination) return null;
            if (!ctx.__prismGain) {
                try {
                    const g = ctx.createGain();
                    g.__prismIsMaster = true;
                    g.gain.value = window.__prismVol;
                    origConnect.call(g, ctx.destination);
                    ctx.__prismGain = g;
                    trackedContexts.add(ctx);
                } catch (e) {
                    return null;
                }
            }
            return ctx.__prismGain;
        }

        AudioNodeProto.connect = function(dest) {
            try {
                const ctx = this && this.context;
                if (ctx && dest === ctx.destination && !this.__prismIsMaster) {
                    const master = ensureMasterGain(ctx);
                    if (master) {
                        const outIdx = (arguments.length > 1 && typeof arguments[1] === 'number') ? arguments[1] : 0;
                        origConnect.call(this, master, outIdx, 0);
                        return dest;
                    }
                }
            } catch (e) {}
            return origConnect.apply(this, arguments);
        };
    }

    window.__prismSetVolume = function(v) {
        const vol = Math.max(0, Math.min(1, Number(v) || 0));
        window.__prismVol = vol;
        window.__prismInitVol = vol;
        try {
            document.querySelectorAll('video,audio').forEach(function(el) {
                tracked.add(el);
                syncEl(el);
            });
        } catch (e) {}
        tracked.forEach(function(el) { syncEl(el); });
        trackedContexts.forEach(function(ctx) {
            try {
                if (ctx && ctx.__prismGain && ctx.__prismGain.gain) {
                    ctx.__prismGain.gain.value = vol;
                    if (typeof ctx.__prismGain.gain.setValueAtTime === 'function') {
                        ctx.__prismGain.gain.setValueAtTime(vol, ctx.currentTime || 0);
                    }
                }
            } catch (e) {}
        });
    };
})();
)JS";

// Dedicated background STA thread owning the shared D3D11 device, Windows.UI.Composition
// Compositor, hidden parent HWND, and shared ICoreWebView2Environment3.
class WebView2StaEngine
{
public:
    static WebView2StaEngine& instance()
    {
        static WebView2StaEngine sEngine;
        return sEngine;
    }

    bool ensureStarted()
    {
        std::unique_lock<std::mutex> lock(mInitMutex);
        if (mStarted)
        {
            return mReadyOk;
        }
        mStarted = true;
        mThread = std::thread([this]() { threadMain(); });
        mInitCV.wait(lock, [this]() { return mInitDone; });
        return mReadyOk;
    }

    void post(std::function<void()> fn)
    {
        if (!ensureStarted())
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mTaskMutex);
            mTasks.push_back(std::move(fn));
        }
        if (mHwnd)
        {
            PostMessageW(mHwnd, WM_WV2_DRAIN_TASKS, 0, 0);
        }
    }

    ID3D11Device* d3dDevice() const { return mD3DDevice.Get(); }
    ID3D11DeviceContext* d3dContext() const { return mD3DContext.Get(); }
    HWND parentHwnd() const { return mHwnd; }
    const winrt::Windows::UI::Composition::Compositor& compositor() const { return mCompositor; }
    const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtD3DDevice() const { return mWinrtD3DDevice; }

    void withEnvironment(std::function<void(ICoreWebView2Environment3*)> cb)
    {
        post([this, cb = std::move(cb)]() mutable {
            if (mEnv3)
            {
                cb(mEnv3.Get());
            }
            else if (!mEnvFailed)
            {
                mPendingEnvCallbacks.push_back(std::move(cb));
            }
        });
    }

private:
    WebView2StaEngine() = default;

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_WV2_DRAIN_TASKS)
        {
            auto* self = reinterpret_cast<WebView2StaEngine*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (self)
            {
                self->drainTasks();
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void drainTasks()
    {
        std::deque<std::function<void()>> batch;
        {
            std::lock_guard<std::mutex> lock(mTaskMutex);
            batch.swap(mTasks);
        }
        for (auto& fn : batch)
        {
            if (fn)
            {
                fn();
            }
        }
    }

    void threadMain()
    {
        winrt::init_apartment(winrt::apartment_type::single_threaded);

        DispatcherQueueOptions dqOpts{};
        dqOpts.dwSize = sizeof(dqOpts);
        dqOpts.threadType = DQTYPE_THREAD_CURRENT;
        dqOpts.apartmentType = DQTAT_COM_STA;
        winrt::Windows::System::DispatcherQueueController dqc{ nullptr };
        HRESULT hr = CreateDispatcherQueueController(
            dqOpts,
            reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(winrt::put_abi(dqc)));

        bool ok = SUCCEEDED(hr);
        if (ok)
        {
            WNDCLASSW wc{};
            wc.lpfnWndProc = &WebView2StaEngine::wndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"PrismWV2MoapHostWnd";
            RegisterClassW(&wc);

            mHwnd = CreateWindowExW(
                WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                wc.lpszClassName,
                L"PrismWV2Host",
                WS_POPUP,
                -32000, -32000, 16, 16,
                nullptr, nullptr, wc.hInstance, nullptr);
            ok = (mHwnd != nullptr);
            if (ok)
            {
                SetWindowLongPtrW(mHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            }
        }

        if (ok)
        {
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_HARDWARE,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                &fl, 1,
                D3D11_SDK_VERSION,
                &mD3DDevice,
                nullptr,
                &mD3DContext);
            ok = SUCCEEDED(hr) && mD3DDevice && mD3DContext;
        }

        if (ok)
        {
            ComPtr<ID3D10Multithread> mt;
            if (SUCCEEDED(mD3DDevice.As(&mt)) && mt)
            {
                mt->SetMultithreadProtected(TRUE);
            }

            ComPtr<IDXGIDevice> dxgiDevice;
            ok = SUCCEEDED(mD3DDevice.As(&dxgiDevice)) && dxgiDevice;
            if (ok)
            {
                winrt::com_ptr<::IInspectable> inspectable;
                ok = SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put()));
                if (ok)
                {
                    mWinrtD3DDevice = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
                    mCompositor = winrt::Windows::UI::Composition::Compositor();
                }
            }
        }

        if (ok)
        {
            std::wstring cacheDir;
            {
                std::lock_guard<std::mutex> lock(getCacheDirMutex());
                cacheDir = getConfiguredCacheDir();
            }
            if (cacheDir.empty())
            {
                wchar_t localAppData[MAX_PATH]{};
                DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
                if (n > 0 && n < MAX_PATH)
                {
                    cacheDir = std::wstring(localAppData) + L"\\Prism_WebView2_MOAP";
                }
                else
                {
                    wchar_t tempPath[MAX_PATH]{};
                    GetTempPathW(MAX_PATH, tempPath);
                    cacheDir = std::wstring(tempPath) + L"Prism_WebView2_MOAP";
                }
            }

            ComPtr<ICoreWebView2EnvironmentOptions> opts;
            opts.Attach(new MinimalEnvOptions(
                L"--autoplay-policy=no-user-gesture-required "
                L"--disable-background-timer-throttling "
                L"--disable-renderer-backgrounding"));

            hr = CreateCoreWebView2EnvironmentWithOptions(
                nullptr,
                cacheDir.c_str(),
                opts.Get(),
                Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                    [this](HRESULT envHr, ICoreWebView2Environment* env) -> HRESULT {
                        if (SUCCEEDED(envHr) && env)
                        {
                            env->QueryInterface(IID_PPV_ARGS(&mEnv3));
                        }
                        if (!mEnv3)
                        {
                            mEnvFailed = true;
                        }
                        else
                        {
                            auto waiters = std::move(mPendingEnvCallbacks);
                            mPendingEnvCallbacks.clear();
                            for (auto& cb : waiters)
                            {
                                if (cb) cb(mEnv3.Get());
                            }
                        }
                        return S_OK;
                    }).Get());
            if (FAILED(hr))
            {
                mEnvFailed = true;
                ok = false;
            }
        }

        {
            std::lock_guard<std::mutex> lock(mInitMutex);
            mReadyOk = ok;
            mInitDone = true;
        }
        mInitCV.notify_all();

        if (!ok)
        {
            return;
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    std::mutex mInitMutex;
    std::condition_variable mInitCV;
    std::thread mThread;
    bool mStarted = false;
    bool mInitDone = false;
    bool mReadyOk = false;

    HWND mHwnd = nullptr;
    std::mutex mTaskMutex;
    std::deque<std::function<void()>> mTasks;

    ComPtr<ID3D11Device> mD3DDevice;
    ComPtr<ID3D11DeviceContext> mD3DContext;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice mWinrtD3DDevice{ nullptr };
    winrt::Windows::UI::Composition::Compositor mCompositor{ nullptr };
    ComPtr<ICoreWebView2Environment3> mEnv3;
    bool mEnvFailed = false;
    std::vector<std::function<void(ICoreWebView2Environment3*)>> mPendingEnvCallbacks;
};
} // namespace

struct WebView2MoapHost::MoapSlot : public std::enable_shared_from_this<WebView2MoapHost::MoapSlot>
{
    std::atomic<bool> alive{ true };
    std::atomic<bool> frameReady{ false };
    std::atomic<bool> hasFrame{ false };
    std::atomic<bool> useCpuFallback{ false };

    // Protected by frameMutex (shared between STA FrameArrived and main OpenGL thread)
    std::mutex frameMutex;
    ComPtr<ID3D11Texture2D> sharedTex;
    ComPtr<ID3D11Texture2D> stagingTex;
    uint32_t texW = 0;
    uint32_t texH = 0;
    uint32_t capturedW = 0;
    uint32_t capturedH = 0;
    uint64_t texGeneration = 0;
    std::vector<uint8_t> cpuBgraFlipped;

    // Protected by eventMutex
    std::mutex eventMutex;
    std::vector<WebView2MoapHost::HostEvent> events;

    // STA-thread-only WebView2 & capture objects
    uint32_t desiredW = 1024;
    uint32_t desiredH = 1024;
    std::wstring pendingUrl;
    std::wstring desiredUserAgent;
    double desiredZoom = 1.0;
    float desiredVolume = 1.0f;
    bool desiredFocused = false;
    std::vector<std::wstring> pendingScripts;

    winrt::Windows::UI::Composition::ContainerVisual rootVisual{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem captureItem{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool framePool{ nullptr };
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::FrameArrived_revoker frameRevoker;
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession captureSession{ nullptr };

    ComPtr<ICoreWebView2CompositionController> compCtrl;
    ComPtr<ICoreWebView2Controller> ctrl;
    ComPtr<ICoreWebView2> webview;
    ComPtr<ICoreWebView2_8> webview8;
    std::vector<ComPtr<ICoreWebView2Frame2>> childFrames;
    std::wstring dynamicVolScriptId;
    uint64_t volScriptSeq = 0;

    void pushEvent(EventType type, std::string text = {}, int intVal = 0)
    {
        if (!alive.load(std::memory_order_acquire))
        {
            return;
        }
        BOOL back = FALSE;
        BOOL fwd = FALSE;
        if (webview)
        {
            webview->get_CanGoBack(&back);
            webview->get_CanGoForward(&fwd);
        }
        HostEvent ev;
        ev.type = type;
        ev.text = std::move(text);
        ev.intValue = intVal;
        ev.canGoBack = (back == TRUE);
        ev.canGoForward = (fwd == TRUE);
        std::lock_guard<std::mutex> lock(eventMutex);
        events.push_back(std::move(ev));
    }

    bool recreateCaptureResourcesOnSta(uint32_t w, uint32_t h)
    {
        w = std::clamp(w, 16u, 2048u);
        h = std::clamp(h, 16u, 2048u);
        auto& eng = WebView2StaEngine::instance();
        ID3D11Device* dev = eng.d3dDevice();
        if (!dev) return false;

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

        ComPtr<ID3D11Texture2D> newShared;
        if (FAILED(dev->CreateTexture2D(&desc, nullptr, &newShared)) || !newShared)
        {
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(frameMutex);
            sharedTex = newShared;
            stagingTex.Reset();
            texW = w;
            texH = h;
            capturedW = 0;
            capturedH = 0;
            ++texGeneration;
            hasFrame.store(false, std::memory_order_release);
            frameReady.store(false, std::memory_order_release);
        }

        if (!rootVisual)
        {
            rootVisual = eng.compositor().CreateContainerVisual();
        }
        rootVisual.Size({ static_cast<float>(w), static_cast<float>(h) });

        if (!captureItem)
        {
            try
            {
                captureItem = winrt::Windows::Graphics::Capture::GraphicsCaptureItem::CreateFromVisual(rootVisual);
            }
            catch (...)
            {
                return false;
            }
        }

        const winrt::Windows::Graphics::SizeInt32 capSize{ static_cast<int32_t>(w), static_cast<int32_t>(h) };
        if (!framePool)
        {
            framePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::Create(
                eng.winrtD3DDevice(),
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                capSize);

            std::weak_ptr<MoapSlot> weakSelf = shared_from_this();
            frameRevoker = framePool.FrameArrived(winrt::auto_revoke, [weakSelf](auto const& sender, auto const&) {
                auto self = weakSelf.lock();
                if (!self || !self->alive.load(std::memory_order_acquire))
                {
                    return;
                }
                auto frame = sender.TryGetNextFrame();
                if (!frame)
                {
                    return;
                }
                auto surface = frame.Surface();
                if (!surface)
                {
                    return;
                }
                auto access = surface.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                if (!access)
                {
                    return;
                }
                ComPtr<ID3D11Texture2D> srcTex;
                if (FAILED(access->GetInterface(IID_PPV_ARGS(&srcTex))) || !srcTex)
                {
                    return;
                }

                D3D11_TEXTURE2D_DESC srcDesc{};
                srcTex->GetDesc(&srcDesc);

                auto& engine = WebView2StaEngine::instance();
                ID3D11DeviceContext* ctx = engine.d3dContext();
                ID3D11Device* d3d = engine.d3dDevice();
                if (!ctx || !d3d)
                {
                    return;
                }

                std::lock_guard<std::mutex> lock(self->frameMutex);
                if (!self->sharedTex || self->texW == 0 || self->texH == 0)
                {
                    return;
                }

                const uint32_t copyW = std::min(srcDesc.Width, self->texW);
                const uint32_t copyH = std::min(srcDesc.Height, self->texH);
                if (copyW == 0 || copyH == 0)
                {
                    return;
                }

                D3D11_BOX box{ 0, 0, 0, copyW, copyH, 1 };
                if (!self->useCpuFallback.load(std::memory_order_relaxed))
                {
                    ctx->CopySubresourceRegion(self->sharedTex.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);
                    ctx->Flush();
                }
                else
                {
                    if (!self->stagingTex)
                    {
                        D3D11_TEXTURE2D_DESC stDesc{};
                        stDesc.Width = self->texW;
                        stDesc.Height = self->texH;
                        stDesc.MipLevels = 1;
                        stDesc.ArraySize = 1;
                        stDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                        stDesc.SampleDesc.Count = 1;
                        stDesc.Usage = D3D11_USAGE_STAGING;
                        stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        if (FAILED(d3d->CreateTexture2D(&stDesc, nullptr, &self->stagingTex)))
                        {
                            return;
                        }
                    }
                    ctx->CopySubresourceRegion(self->stagingTex.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (SUCCEEDED(ctx->Map(self->stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
                    {
                        const size_t rowBytes = static_cast<size_t>(copyW) * 4;
                        self->cpuBgraFlipped.resize(rowBytes * copyH);
                        for (uint32_t y = 0; y < copyH; ++y)
                        {
                            const auto* srcRow = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(copyH - 1 - y) * mapped.RowPitch;
                            auto* dstRow = self->cpuBgraFlipped.data() + static_cast<size_t>(y) * rowBytes;
                            memcpy(dstRow, srcRow, rowBytes);
                            for (size_t px = 3; px < rowBytes; px += 4)
                            {
                                dstRow[px] = 0xFF;
                            }
                        }
                        ctx->Unmap(self->stagingTex.Get(), 0);
                    }
                }

                self->capturedW = copyW;
                self->capturedH = copyH;
                self->hasFrame.store(true, std::memory_order_release);
                self->frameReady.store(true, std::memory_order_release);
            });

            captureSession = framePool.CreateCaptureSession(captureItem);
            try { captureSession.IsCursorCaptureEnabled(false); } catch (...) {}
            try { captureSession.IsBorderRequired(false); } catch (...) {}
            captureSession.StartCapture();
        }
        else
        {
            framePool.Recreate(
                eng.winrtD3DDevice(),
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                capSize);
        }

        if (ctrl)
        {
            RECT bounds{ 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
            ctrl->put_Bounds(bounds);
        }
        return true;
    }

    void updateDocCreatedVolumeScriptOnSta()
    {
        if (!webview) return;
        const float clamped = std::clamp(desiredVolume, 0.0f, 1.0f);
        if (!dynamicVolScriptId.empty())
        {
            webview->RemoveScriptToExecuteOnDocumentCreated(dynamicVolScriptId.c_str());
            dynamicVolScriptId.clear();
        }
        wchar_t initJs[128];
        swprintf_s(
            initJs,
            L"window.__prismInitVol=%.4f;if(window.__prismSetVolume)window.__prismSetVolume(%.4f);",
            clamped,
            clamped);
        const uint64_t seq = ++volScriptSeq;
        std::weak_ptr<MoapSlot> weakSelf = shared_from_this();
        webview->AddScriptToExecuteOnDocumentCreated(
            initJs,
            Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                [weakSelf, seq](HRESULT hr, LPCWSTR id) -> HRESULT {
                    auto self = weakSelf.lock();
                    if (!self || !self->alive.load(std::memory_order_acquire) || FAILED(hr) || !id)
                    {
                        return S_OK;
                    }
                    if (self->volScriptSeq == seq)
                    {
                        self->dynamicVolScriptId = id;
                    }
                    else if (self->webview)
                    {
                        self->webview->RemoveScriptToExecuteOnDocumentCreated(id);
                    }
                    return S_OK;
                }).Get());
    }

    void applyVolumeOnSta(bool refreshDocCreatedScript = false)
    {
        if (!webview) return;
        const float clamped = std::clamp(desiredVolume, 0.0f, 1.0f);
        const BOOL shouldMute = (clamped <= 0.001f) ? TRUE : FALSE;
        if (webview8)
        {
            webview8->put_IsMuted(shouldMute);
        }
        if (refreshDocCreatedScript)
        {
            updateDocCreatedVolumeScriptOnSta();
        }
        wchar_t js[128];
        swprintf_s(
            js,
            L"window.__prismInitVol=%.4f;if(window.__prismSetVolume)window.__prismSetVolume(%.4f);",
            clamped,
            clamped);
        webview->ExecuteScript(js, nullptr);

        for (auto it = childFrames.begin(); it != childFrames.end();)
        {
            BOOL dead = TRUE;
            if (!(*it) || FAILED((*it)->IsDestroyed(&dead)) || dead)
            {
                it = childFrames.erase(it);
            }
            else
            {
                (*it)->ExecuteScript(js, nullptr);
                ++it;
            }
        }
    }

    void teardownOnSta()
    {
        childFrames.clear();
        dynamicVolScriptId.clear();
        frameRevoker.revoke();
        if (captureSession)
        {
            try { captureSession.Close(); } catch (...) {}
            captureSession = nullptr;
        }
        if (framePool)
        {
            try { framePool.Close(); } catch (...) {}
            framePool = nullptr;
        }
        captureItem = nullptr;
        if (compCtrl)
        {
            compCtrl->put_RootVisualTarget(nullptr);
        }
        if (ctrl)
        {
            ctrl->Close();
        }
        webview8.Reset();
        webview.Reset();
        ctrl.Reset();
        compCtrl.Reset();
        rootVisual = nullptr;

        std::lock_guard<std::mutex> lock(frameMutex);
        sharedTex.Reset();
        stagingTex.Reset();
        cpuBgraFlipped.clear();
    }
};

WebView2MoapHost::WebView2MoapHost() = default;

WebView2MoapHost::~WebView2MoapHost()
{
    shutdown();
}

bool WebView2MoapHost::isSupported()
{
    static int sCached = -1;
    if (sCached < 0)
    {
        LPWSTR versionInfo = nullptr;
        const HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(nullptr, &versionInfo);
        const bool ok = SUCCEEDED(hr) && versionInfo != nullptr && *versionInfo != L'\0';
        if (versionInfo)
        {
            CoTaskMemFree(versionInfo);
        }
        sCached = ok ? 1 : 0;
    }
    return sCached == 1;
}

void WebView2MoapHost::setCacheRootDir(const std::string& utf8CacheDir)
{
    std::lock_guard<std::mutex> lock(getCacheDirMutex());
    getConfiguredCacheDir() = utf8ToWide(utf8CacheDir);
}

bool WebView2MoapHost::init(uint32_t width, uint32_t height, const std::string& userAgent, double zoomFactor)
{
    shutdown();

    if (!isSupported())
    {
        return false;
    }
    if (!WebView2StaEngine::instance().ensureStarted())
    {
        return false;
    }

    mWidth = std::clamp(width > 0 ? width : 1024u, 16u, 2048u);
    mHeight = std::clamp(height > 0 ? height : 1024u, 16u, 2048u);

    auto slot = std::make_shared<MoapSlot>();
    slot->desiredW = mWidth;
    slot->desiredH = mHeight;
    slot->desiredUserAgent = utf8ToWide(userAgent);
    slot->desiredZoom = zoomFactor > 0.05 ? zoomFactor : 1.0;
    mSlot = slot;
    mInitialized = true;

    WebView2StaEngine::instance().withEnvironment([slot](ICoreWebView2Environment3* env3) {
        if (!slot->alive.load(std::memory_order_acquire) || !env3)
        {
            return;
        }
        if (!slot->recreateCaptureResourcesOnSta(slot->desiredW, slot->desiredH))
        {
            return;
        }

        std::weak_ptr<MoapSlot> weakSlot = slot;
        env3->CreateCoreWebView2CompositionController(
            WebView2StaEngine::instance().parentHwnd(),
            Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                [weakSlot](HRESULT hr, ICoreWebView2CompositionController* comp) -> HRESULT {
                    auto s = weakSlot.lock();
                    if (!s || !s->alive.load(std::memory_order_acquire) || FAILED(hr) || !comp)
                    {
                        return S_OK;
                    }

                    s->compCtrl = comp;
                    comp->QueryInterface(IID_PPV_ARGS(&s->ctrl));
                    if (!s->ctrl)
                    {
                        return S_OK;
                    }

                    ComPtr<ICoreWebView2Controller2> ctrl2;
                    if (SUCCEEDED(s->ctrl.As(&ctrl2)) && ctrl2)
                    {
                        COREWEBVIEW2_COLOR white{ 255, 255, 255, 255 };
                        ctrl2->put_DefaultBackgroundColor(white);
                    }

                    ComPtr<ICoreWebView2Controller3> ctrl3;
                    if (SUCCEEDED(s->ctrl.As(&ctrl3)) && ctrl3)
                    {
                        ctrl3->put_ShouldDetectMonitorScaleChanges(FALSE);
                        ctrl3->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS);
                        ctrl3->put_RasterizationScale(1.0);
                    }

                    RECT bounds{ 0, 0, static_cast<LONG>(s->desiredW), static_cast<LONG>(s->desiredH) };
                    s->ctrl->put_Bounds(bounds);
                    s->ctrl->put_ZoomFactor(s->desiredZoom);
                    s->ctrl->put_IsVisible(TRUE);
                    comp->put_RootVisualTarget(winrt::get_unknown(s->rootVisual));

                    s->ctrl->get_CoreWebView2(&s->webview);
                    if (!s->webview)
                    {
                        return S_OK;
                    }
                    s->webview.As(&s->webview8);

                    ComPtr<ICoreWebView2Settings> settings;
                    if (SUCCEEDED(s->webview->get_Settings(&settings)) && settings)
                    {
                        settings->put_IsScriptEnabled(TRUE);
                        settings->put_AreDefaultScriptDialogsEnabled(FALSE);
                        settings->put_IsStatusBarEnabled(FALSE);
                        settings->put_AreDevToolsEnabled(FALSE);

                        if (!s->desiredUserAgent.empty())
                        {
                            ComPtr<ICoreWebView2Settings2> settings2;
                            if (SUCCEEDED(settings.As(&settings2)) && settings2)
                            {
                                settings2->put_UserAgent(s->desiredUserAgent.c_str());
                            }
                        }
                    }

                    s->webview->AddScriptToExecuteOnDocumentCreated(kSpatialVolumeInitScript, nullptr);
                    s->applyVolumeOnSta(true);

                    ComPtr<ICoreWebView2_2> webview2;
                    if (SUCCEEDED(s->webview.As(&webview2)) && webview2)
                    {
                        webview2->add_DOMContentLoaded(
                            Callback<ICoreWebView2DOMContentLoadedEventHandler>(
                                [weakSlot](ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs*) -> HRESULT {
                                    auto sl = weakSlot.lock();
                                    if (sl && sl->alive.load(std::memory_order_acquire))
                                    {
                                        sl->applyVolumeOnSta(false);
                                    }
                                    return S_OK;
                                }).Get(), nullptr);
                    }

                    ComPtr<ICoreWebView2_4> webview4;
                    if (SUCCEEDED(s->webview.As(&webview4)) && webview4)
                    {
                        webview4->add_FrameCreated(
                            Callback<ICoreWebView2FrameCreatedEventHandler>(
                                [weakSlot](ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* args) -> HRESULT {
                                    auto sl = weakSlot.lock();
                                    if (!sl || !sl->alive.load(std::memory_order_acquire) || !args) return S_OK;
                                    ComPtr<ICoreWebView2Frame> frame;
                                    if (FAILED(args->get_Frame(&frame)) || !frame) return S_OK;
                                    ComPtr<ICoreWebView2Frame2> frame2;
                                    if (FAILED(frame.As(&frame2)) || !frame2) return S_OK;

                                    sl->childFrames.push_back(frame2);
                                    sl->applyVolumeOnSta(false);

                                    frame2->add_DOMContentLoaded(
                                        Callback<ICoreWebView2FrameDOMContentLoadedEventHandler>(
                                            [weakSlot](ICoreWebView2Frame*, ICoreWebView2DOMContentLoadedEventArgs*) -> HRESULT {
                                                auto inner = weakSlot.lock();
                                                if (inner && inner->alive.load(std::memory_order_acquire))
                                                {
                                                    inner->applyVolumeOnSta(false);
                                                }
                                                return S_OK;
                                            }).Get(), nullptr);

                                    frame2->add_NavigationCompleted(
                                        Callback<ICoreWebView2FrameNavigationCompletedEventHandler>(
                                            [weakSlot](ICoreWebView2Frame*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                                                auto inner = weakSlot.lock();
                                                if (inner && inner->alive.load(std::memory_order_acquire))
                                                {
                                                    inner->applyVolumeOnSta(false);
                                                }
                                                return S_OK;
                                            }).Get(), nullptr);
                                    return S_OK;
                                }).Get(), nullptr);
                    }

                    // Event hooks
                    s->webview->add_NavigationStarting(
                        Callback<ICoreWebView2NavigationStartingEventHandler>(
                            [weakSlot](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                                auto sl = weakSlot.lock();
                                if (!sl || !sl->alive.load(std::memory_order_acquire) || !args) return S_OK;
                                LPWSTR uri = nullptr;
                                if (SUCCEEDED(args->get_Uri(&uri)) && uri)
                                {
                                    std::string u8 = wideToUtf8(uri);
                                    CoTaskMemFree(uri);
                                    if (u8.rfind("secondlife:", 0) == 0 || u8.rfind("hop:", 0) == 0)
                                    {
                                        args->put_Cancel(TRUE);
                                        sl->pushEvent(EventType::ExternalLinkNoFollow, std::move(u8));
                                        return S_OK;
                                    }
                                    sl->pushEvent(EventType::NavigateBegin, u8);
                                    sl->pushEvent(EventType::ProgressChanged, {}, 15);
                                }
                                return S_OK;
                            }).Get(), nullptr);

                    s->webview->add_SourceChanged(
                        Callback<ICoreWebView2SourceChangedEventHandler>(
                            [weakSlot](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
                                auto sl = weakSlot.lock();
                                if (!sl || !sl->alive.load(std::memory_order_acquire) || !sender) return S_OK;
                                LPWSTR src = nullptr;
                                if (SUCCEEDED(sender->get_Source(&src)) && src)
                                {
                                    std::string u8 = wideToUtf8(src);
                                    CoTaskMemFree(src);
                                    sl->pushEvent(EventType::LocationChanged, std::move(u8));
                                }
                                return S_OK;
                            }).Get(), nullptr);

                    s->webview->add_NavigationCompleted(
                        Callback<ICoreWebView2NavigationCompletedEventHandler>(
                            [weakSlot](ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                                auto sl = weakSlot.lock();
                                if (!sl || !sl->alive.load(std::memory_order_acquire) || !sender) return S_OK;
                                BOOL ok = FALSE;
                                if (args) args->get_IsSuccess(&ok);
                                LPWSTR src = nullptr;
                                std::string u8;
                                if (SUCCEEDED(sender->get_Source(&src)) && src)
                                {
                                    u8 = wideToUtf8(src);
                                    CoTaskMemFree(src);
                                }
                                sl->applyVolumeOnSta();
                                sl->pushEvent(EventType::ProgressChanged, {}, 100);
                                sl->pushEvent(EventType::NavigateComplete, std::move(u8), ok ? 200 : 0);
                                return S_OK;
                            }).Get(), nullptr);

                    s->webview->add_DocumentTitleChanged(
                        Callback<ICoreWebView2DocumentTitleChangedEventHandler>(
                            [weakSlot](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                                auto sl = weakSlot.lock();
                                if (!sl || !sl->alive.load(std::memory_order_acquire) || !sender) return S_OK;
                                LPWSTR title = nullptr;
                                if (SUCCEEDED(sender->get_DocumentTitle(&title)) && title)
                                {
                                    std::string u8 = wideToUtf8(title);
                                    CoTaskMemFree(title);
                                    sl->pushEvent(EventType::TitleChanged, std::move(u8));
                                }
                                return S_OK;
                            }).Get(), nullptr);

                    s->webview->add_NewWindowRequested(
                        Callback<ICoreWebView2NewWindowRequestedEventHandler>(
                            [weakSlot](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                                auto sl = weakSlot.lock();
                                if (!sl || !sl->alive.load(std::memory_order_acquire) || !args) return S_OK;
                                // Never pop up external desktop windows over the 3D viewer.
                                args->put_Handled(TRUE);
                                LPWSTR uri = nullptr;
                                if (SUCCEEDED(args->get_Uri(&uri)) && uri)
                                {
                                    std::string u8 = wideToUtf8(uri);
                                    if (u8.rfind("secondlife:", 0) == 0 || u8.rfind("hop:", 0) == 0)
                                    {
                                        CoTaskMemFree(uri);
                                        sl->pushEvent(EventType::ExternalLinkNoFollow, std::move(u8));
                                    }
                                    else
                                    {
                                        if (sender) sender->Navigate(uri);
                                        CoTaskMemFree(uri);
                                    }
                                }
                                return S_OK;
                            }).Get(), nullptr);

                    comp->add_CursorChanged(
                        Callback<ICoreWebView2CursorChangedEventHandler>(
                            [weakSlot](ICoreWebView2CompositionController* sender, IUnknown*) -> HRESULT {
                                auto sl = weakSlot.lock();
                                if (!sl || !sl->alive.load(std::memory_order_acquire) || !sender) return S_OK;
                                UINT32 sysId = 0;
                                if (SUCCEEDED(sender->get_SystemCursorId(&sysId)))
                                {
                                    sl->pushEvent(EventType::CursorChanged, mapSystemCursorToViewerName(sysId));
                                }
                                return S_OK;
                            }).Get(), nullptr);

                    if (!s->pendingUrl.empty())
                    {
                        s->webview->Navigate(s->pendingUrl.c_str());
                    }
                    for (const auto& js : s->pendingScripts)
                    {
                        s->webview->ExecuteScript(js.c_str(), nullptr);
                    }
                    s->pendingScripts.clear();
                    return S_OK;
                }).Get());
    });

    return true;
}

void WebView2MoapHost::releaseGLInterop()
{
    auto& glx = getGLInterop();
    if (mWglDXTexture && glx.hDXDevice && glx.unregisterObject)
    {
        glx.unregisterObject(glx.hDXDevice, static_cast<HANDLE>(mWglDXTexture));
        mWglDXTexture = nullptr;
    }
    if (mInteropGLTex != 0)
    {
        const GLuint tex = mInteropGLTex;
        glDeleteTextures(1, &tex);
        mInteropGLTex = 0;
    }
    mRegisteredTexGen = 0;
    mLastBlittedTargetTex = 0;
    mLastBlittedTargetW = 0;
    mLastBlittedTargetH = 0;
    mFboValidated = false;
}

bool WebView2MoapHost::hasCapturedFrame() const
{
    return mInitialized && mSlot && mSlot->hasFrame.load(std::memory_order_acquire);
}

void WebView2MoapHost::shutdown()
{
    releaseGLInterop();

    if (mSlot)
    {
        auto slot = std::move(mSlot);
        slot->alive.store(false, std::memory_order_release);
        WebView2StaEngine::instance().post([slot]() {
            slot->teardownOnSta();
        });
    }
    mInitialized = false;
    mWidth = 0;
    mHeight = 0;
    mPressedMouseButtons = 0;
    mLastSentVolume = -1.0f;
}

void WebView2MoapHost::resize(uint32_t width, uint32_t height)
{
    if (!mInitialized || !mSlot)
    {
        return;
    }
    const uint32_t clampedW = std::clamp(width > 0 ? width : 1024u, 16u, 2048u);
    const uint32_t clampedH = std::clamp(height > 0 ? height : 1024u, 16u, 2048u);
    if (clampedW == mWidth && clampedH == mHeight)
    {
        return;
    }
    mWidth = clampedW;
    mHeight = clampedH;

    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, clampedW, clampedH]() {
        if (!slot->alive.load(std::memory_order_acquire)) return;
        slot->desiredW = clampedW;
        slot->desiredH = clampedH;
        slot->recreateCaptureResourcesOnSta(clampedW, clampedH);
    });
}

bool WebView2MoapHost::hasPendingGLBlit(uint32_t targetGlTex, uint32_t targetTexWidth, uint32_t targetTexHeight) const
{
    if (!mInitialized || !mSlot || targetGlTex == 0 || targetTexWidth == 0 || targetTexHeight == 0)
    {
        return false;
    }
    if (mSlot->frameReady.load(std::memory_order_acquire))
    {
        return true;
    }
    const bool targetChanged =
        (targetGlTex != mLastBlittedTargetTex) ||
        (targetTexWidth != mLastBlittedTargetW) ||
        (targetTexHeight != mLastBlittedTargetH);
    return targetChanged && mSlot->hasFrame.load(std::memory_order_acquire);
}

bool WebView2MoapHost::updateGLTexture(
    uint32_t targetGlTex,
    uint32_t targetTexWidth,
    uint32_t targetTexHeight,
    uint32_t restoreFbo,
    uint32_t restoreTex2D)
{
    if (!mInitialized || !mSlot || targetGlTex == 0 || targetTexWidth == 0 || targetTexHeight == 0)
    {
        return false;
    }

    const bool targetChanged =
        (targetGlTex != mLastBlittedTargetTex) ||
        (targetTexWidth != mLastBlittedTargetW) ||
        (targetTexHeight != mLastBlittedTargetH);

    // Fast path: 0.000 ms atomic read when the web page hasn't repainted and target GL texture hasn't been recreated.
    if (!mSlot->frameReady.load(std::memory_order_acquire))
    {
        if (!targetChanged || !mSlot->hasFrame.load(std::memory_order_acquire))
        {
            return false;
        }
    }

    if (targetChanged)
    {
        mFboValidated = false;
    }

    ID3D11Device* d3dDevice = WebView2StaEngine::instance().d3dDevice();
    auto& glx = getGLInterop();
    const bool canInterop = !mSlot->useCpuFallback.load(std::memory_order_relaxed) && glx.ensureInit(d3dDevice);

    std::lock_guard<std::mutex> lock(mSlot->frameMutex);
    if (!mSlot->frameReady.load(std::memory_order_relaxed) &&
        (!targetChanged || !mSlot->hasFrame.load(std::memory_order_relaxed)))
    {
        return false;
    }

    const uint32_t copyW = std::min(mSlot->capturedW, targetTexWidth);
    const uint32_t copyH = std::min(mSlot->capturedH, targetTexHeight);
    if (copyW == 0 || copyH == 0)
    {
        mSlot->frameReady.store(false, std::memory_order_release);
        return false;
    }

    if (canInterop && mSlot->sharedTex)
    {
        if (mRegisteredTexGen != mSlot->texGeneration || !mWglDXTexture)
        {
            releaseGLInterop();
            GLuint newTex = 0;
            glGenTextures(1, &newTex);
            mInteropGLTex = newTex;
            mWglDXTexture = glx.registerObject(
                glx.hDXDevice,
                mSlot->sharedTex.Get(),
                mInteropGLTex,
                GL_TEXTURE_2D,
                kWglAccessReadOnlyNV);
            if (!mWglDXTexture)
            {
                releaseGLInterop();
                mSlot->useCpuFallback.store(true, std::memory_order_relaxed);
                mSlot->frameReady.store(false, std::memory_order_release);
                return false;
            }
            mRegisteredTexGen = mSlot->texGeneration;
        }

        HANDLE hObj = static_cast<HANDLE>(mWglDXTexture);
        if (glx.lockObjects(glx.hDXDevice, 1, &hObj))
        {
            glx.bindFramebuffer(kGLReadFramebuffer, glx.readFbo);
            glx.framebufferTexture2D(kGLReadFramebuffer, kGLColorAttachment0, GL_TEXTURE_2D, mInteropGLTex, 0);

            glx.bindFramebuffer(kGLDrawFramebuffer, glx.drawFbo);
            glx.framebufferTexture2D(kGLDrawFramebuffer, kGLColorAttachment0, GL_TEXTURE_2D, targetGlTex, 0);

            bool fboOk = mFboValidated;
            if (!fboOk)
            {
                fboOk =
                    (glx.checkFramebufferStatus(kGLReadFramebuffer) == kGLFramebufferComplete) &&
                    (glx.checkFramebufferStatus(kGLDrawFramebuffer) == kGLFramebufferComplete);
                mFboValidated = fboOk;
            }

            if (fboOk)
            {
                // Hardware Y-flip directly into bottom-left (0..copyW, 0..copyH) of targetGlTex
                glx.blitFramebuffer(
                    0, static_cast<GLint>(copyH), static_cast<GLint>(copyW), 0,
                    0, 0, static_cast<GLint>(copyW), static_cast<GLint>(copyH),
                    GL_COLOR_BUFFER_BIT, GL_NEAREST);
            }
            else
            {
                mSlot->useCpuFallback.store(true, std::memory_order_relaxed);
            }

            // Detach textures before unbinding/unlocking so unbound FBOs never pin deleted
            // 16 MB MOAP textures in VRAM or hold mInteropGLTex across wglDXUnlockObjectsNV.
            glx.framebufferTexture2D(kGLReadFramebuffer, kGLColorAttachment0, GL_TEXTURE_2D, 0, 0);
            glx.framebufferTexture2D(kGLDrawFramebuffer, kGLColorAttachment0, GL_TEXTURE_2D, 0, 0);
            glx.bindFramebuffer(kGLFramebuffer, static_cast<GLuint>(restoreFbo));

            glx.unlockObjects(glx.hDXDevice, 1, &hObj);
            if (fboOk)
            {
                mLastBlittedTargetTex = targetGlTex;
                mLastBlittedTargetW = targetTexWidth;
                mLastBlittedTargetH = targetTexHeight;
            }
            mSlot->frameReady.store(false, std::memory_order_release);
            return fboOk;
        }
    }

    // Automatic CPU staging fallback if WGL_NV_DX_interop2 was unavailable on this driver
    mSlot->useCpuFallback.store(true, std::memory_order_relaxed);
    if (!mSlot->cpuBgraFlipped.empty() &&
        mSlot->cpuBgraFlipped.size() >= static_cast<size_t>(copyW) * copyH * 4)
    {
        glBindTexture(GL_TEXTURE_2D, targetGlTex);
        glTexSubImage2D(
            GL_TEXTURE_2D, 0,
            0, 0,
            static_cast<GLsizei>(copyW), static_cast<GLsizei>(copyH),
            kGLBgraFormat, GL_UNSIGNED_BYTE,
            mSlot->cpuBgraFlipped.data());
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(restoreTex2D));
        mLastBlittedTargetTex = targetGlTex;
        mLastBlittedTargetW = targetTexWidth;
        mLastBlittedTargetH = targetTexHeight;
        mSlot->frameReady.store(false, std::memory_order_release);
        return true;
    }

    mSlot->frameReady.store(false, std::memory_order_release);
    return false;
}

void WebView2MoapHost::pollEvents(std::vector<HostEvent>& outEvents)
{
    outEvents.clear();
    if (!mSlot)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(mSlot->eventMutex);
    if (!mSlot->events.empty())
    {
        outEvents.swap(mSlot->events);
    }
}

void WebView2MoapHost::navigate(const std::string& utf8Url)
{
    if (!mSlot) return;
    std::wstring wurl = utf8ToWide(utf8Url);
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, wurl = std::move(wurl)]() {
        if (!slot->alive.load(std::memory_order_acquire)) return;
        slot->pendingUrl = wurl;
        if (slot->webview && !wurl.empty())
        {
            slot->webview->Navigate(wurl.c_str());
        }
    });
}

void WebView2MoapHost::reload(bool /*ignoreCache*/)
{
    if (!mSlot) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            slot->webview->Reload();
        }
    });
}

void WebView2MoapHost::stop()
{
    if (!mSlot) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            slot->webview->Stop();
        }
    });
}

void WebView2MoapHost::goBack()
{
    if (!mSlot) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            BOOL can = FALSE;
            if (SUCCEEDED(slot->webview->get_CanGoBack(&can)) && can)
            {
                slot->webview->GoBack();
            }
        }
    });
}

void WebView2MoapHost::goForward()
{
    if (!mSlot) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            BOOL can = FALSE;
            if (SUCCEEDED(slot->webview->get_CanGoForward(&can)) && can)
            {
                slot->webview->GoForward();
            }
        }
    });
}

void WebView2MoapHost::executeJavaScript(const std::string& utf8Code)
{
    if (!mSlot || utf8Code.empty()) return;
    std::wstring wjs = utf8ToWide(utf8Code);
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, wjs = std::move(wjs)]() {
        if (!slot->alive.load(std::memory_order_acquire)) return;
        if (slot->webview)
        {
            slot->webview->ExecuteScript(wjs.c_str(), nullptr);
        }
        else
        {
            slot->pendingScripts.push_back(wjs);
        }
    });
}

void WebView2MoapHost::setZoomFactor(double factor)
{
    if (!mSlot || factor <= 0.05) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, factor]() {
        if (!slot->alive.load(std::memory_order_acquire)) return;
        slot->desiredZoom = factor;
        if (slot->ctrl)
        {
            slot->ctrl->put_ZoomFactor(factor);
        }
    });
}

void WebView2MoapHost::setUserAgent(const std::string& utf8UserAgent)
{
    if (!mSlot || utf8UserAgent.empty()) return;
    std::wstring wua = utf8ToWide(utf8UserAgent);
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, wua = std::move(wua)]() {
        if (!slot->alive.load(std::memory_order_acquire)) return;
        slot->desiredUserAgent = wua;
        if (slot->webview)
        {
            ComPtr<ICoreWebView2Settings> settings;
            if (SUCCEEDED(slot->webview->get_Settings(&settings)) && settings)
            {
                ComPtr<ICoreWebView2Settings2> settings2;
                if (SUCCEEDED(settings.As(&settings2)) && settings2)
                {
                    settings2->put_UserAgent(wua.c_str());
                }
            }
        }
    });
}

void WebView2MoapHost::clearCache()
{
    if (!mSlot) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            slot->webview->CallDevToolsProtocolMethod(L"Network.clearBrowserCache", L"{}", nullptr);
        }
    });
}

void WebView2MoapHost::clearCookies()
{
    if (!mSlot) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            slot->webview->CallDevToolsProtocolMethod(L"Network.clearBrowserCookies", L"{}", nullptr);
        }
    });
}

void WebView2MoapHost::setVolume(float volume)
{
    if (!mSlot) return;
    const float clamped = std::clamp(volume, 0.0f, 1.0f);
    if (mLastSentVolume >= 0.0f && std::fabs(mLastSentVolume - clamped) < 0.002f)
    {
        return;
    }
    mLastSentVolume = clamped;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, clamped]() {
        if (!slot->alive.load(std::memory_order_acquire)) return;
        slot->desiredVolume = clamped;
        slot->applyVolumeOnSta(true);
    });
}

void WebView2MoapHost::setFocus(bool focused)
{
    if (!mSlot) return;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, focused]() {
        if (!slot->alive.load(std::memory_order_acquire)) return;
        slot->desiredFocused = focused;
        if (!focused && slot->compCtrl)
        {
            POINT pt{ -1, -1 };
            slot->compCtrl->SendMouseInput(
                COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE,
                COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE,
                0,
                pt);
        }
    });
}

void WebView2MoapHost::sendMouseEvent(MouseAction action, int button, int x, int y, uint32_t modifiers)
{
    if (!mSlot) return;
    mLastMouseX = x;
    mLastMouseY = y;

    uint32_t btnBit = 0;
    if (button == 0) btnBit = COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_LEFT_BUTTON;
    else if (button == 1) btnBit = COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_RIGHT_BUTTON;
    else if (button == 2) btnBit = COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_MIDDLE_BUTTON;

    COREWEBVIEW2_MOUSE_EVENT_KIND kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
    switch (action)
    {
    case MouseAction::Down:
        mPressedMouseButtons |= btnBit;
        if (button == 1) kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN;
        else if (button == 2) kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN;
        else kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN;
        break;
    case MouseAction::Up:
        mPressedMouseButtons &= ~btnBit;
        if (button == 1) kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP;
        else if (button == 2) kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP;
        else kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP;
        break;
    case MouseAction::DoubleClick:
        if (button == 1) kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOUBLE_CLICK;
        else if (button == 2) kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOUBLE_CLICK;
        else kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOUBLE_CLICK;
        break;
    case MouseAction::Move:
    default:
        kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
        break;
    }

    uint32_t vkeys = mPressedMouseButtons;
    if (modifiers & kModShift)   vkeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_SHIFT;
    if (modifiers & kModControl) vkeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_CONTROL;

    const POINT pt{ x, y };
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, kind, vkeys, pt]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->compCtrl)
        {
            slot->compCtrl->SendMouseInput(
                kind,
                static_cast<COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS>(vkeys),
                0,
                pt);
        }
    });
}

void WebView2MoapHost::sendScrollEvent(int x, int y, int clicksX, int clicksY, uint32_t modifiers)
{
    if (!mSlot) return;
    if (x == 0 && y == 0)
    {
        if (mLastMouseX > 0 || mLastMouseY > 0)
        {
            x = mLastMouseX;
            y = mLastMouseY;
        }
        else
        {
            x = static_cast<int>(mWidth / 2);
            y = static_cast<int>(mHeight / 2);
        }
    }

    uint32_t vkeys = mPressedMouseButtons;
    if (modifiers & kModShift)   vkeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_SHIFT;
    if (modifiers & kModControl) vkeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_CONTROL;

    const POINT pt{ x, y };
    const int wheelY = -clicksY * 120;
    const int wheelX = -clicksX * 120;
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, vkeys, pt, wheelX, wheelY]() {
        if (!slot->alive.load(std::memory_order_acquire) || !slot->compCtrl) return;
        if (wheelY != 0)
        {
            slot->compCtrl->SendMouseInput(
                COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL,
                static_cast<COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS>(vkeys),
                static_cast<UINT32>(static_cast<int32_t>(wheelY)),
                pt);
        }
        if (wheelX != 0)
        {
            slot->compCtrl->SendMouseInput(
                COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL,
                static_cast<COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS>(vkeys),
                static_cast<UINT32>(static_cast<int32_t>(wheelX)),
                pt);
        }
    });
}

void WebView2MoapHost::sendKeyEvent(bool keyDown, uint32_t /*nativeMsg*/, uint32_t wParam, uint64_t /*lParam*/, uint32_t modifiers)
{
    if (!mSlot || wParam == 0) return;

    // CDP modifiers: Alt=1, Ctrl=2, Meta=4, Shift=8
    int cdpMods = 0;
    if (modifiers & kModAlt)     cdpMods |= 1;
    if (modifiers & kModControl) cdpMods |= 2;
    if (modifiers & kModShift)   cdpMods |= 8;

    std::wstring domKey, domCode;
    mapWinKeyToDom(wParam, domKey, domCode);

    // Use keyDown with "\r" for Enter so forms submit cleanly; rawKeyDown for all other keys
    // so printable characters inserted by sendTextInput (Input.insertText) are not doubled.
    const bool isEnterDown = keyDown && (wParam == VK_RETURN);
    const wchar_t* typeStr = !keyDown ? L"keyUp" : (isEnterDown ? L"keyDown" : L"rawKeyDown");

    wchar_t json[512];
    if (isEnterDown)
    {
        swprintf_s(
            json,
            L"{\"type\":\"%ls\",\"modifiers\":%d,\"windowsVirtualKeyCode\":%u,\"nativeVirtualKeyCode\":%u,"
            L"\"key\":\"%ls\",\"code\":\"%ls\",\"text\":\"\\r\",\"unmodifiedText\":\"\\r\"}",
            typeStr, cdpMods, wParam, wParam, domKey.c_str(), domCode.c_str());
    }
    else
    {
        swprintf_s(
            json,
            L"{\"type\":\"%ls\",\"modifiers\":%d,\"windowsVirtualKeyCode\":%u,\"nativeVirtualKeyCode\":%u,"
            L"\"key\":\"%ls\",\"code\":\"%ls\"}",
            typeStr, cdpMods, wParam, wParam, domKey.c_str(), domCode.c_str());
    }

    std::wstring payload(json);
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, payload = std::move(payload)]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            slot->webview->CallDevToolsProtocolMethod(L"Input.dispatchKeyEvent", payload.c_str(), nullptr);
        }
    });
}

void WebView2MoapHost::sendTextInput(const std::string& utf8Text, uint32_t /*modifiers*/)
{
    if (!mSlot || utf8Text.empty()) return;
    const std::wstring wtext = escapeJsonWide(utf8ToWide(utf8Text));
    if (wtext.empty()) return;

    std::wstring payload = L"{\"text\":\"" + wtext + L"\"}";
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, payload = std::move(payload)]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            slot->webview->CallDevToolsProtocolMethod(L"Input.insertText", payload.c_str(), nullptr);
        }
    });
}

void WebView2MoapHost::editCommand(const std::string& command)
{
    if (!mSlot || command.empty()) return;
    if (command == "paste")
    {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT) && OpenClipboard(nullptr))
        {
            std::string clipUtf8;
            HANDLE hData = GetClipboardData(CF_UNICODETEXT);
            if (hData)
            {
                const auto* wptr = static_cast<const wchar_t*>(GlobalLock(hData));
                if (wptr)
                {
                    clipUtf8 = wideToUtf8(wptr);
                    GlobalUnlock(hData);
                }
            }
            CloseClipboard();
            if (!clipUtf8.empty())
            {
                sendTextInput(clipUtf8, 0);
            }
        }
        return;
    }
    std::wstring wcmd = escapeJsonWide(utf8ToWide(command));
    std::wstring js = L"document.execCommand(\"" + wcmd + L"\");";
    auto slot = mSlot;
    WebView2StaEngine::instance().post([slot, js = std::move(js)]() {
        if (slot->alive.load(std::memory_order_acquire) && slot->webview)
        {
            slot->webview->ExecuteScript(js.c_str(), nullptr);
        }
    });
}

#endif // _WIN32
