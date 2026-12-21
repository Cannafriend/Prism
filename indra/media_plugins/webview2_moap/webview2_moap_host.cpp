#include "webview2_moap_host.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <GL/gl.h>

namespace
{
using PFNWGLDXOPENDEVICENVPROC = HANDLE(WINAPI*)(void* dxDevice);
using PFNWGLDXCLOSEDEVICENVPROC = BOOL(WINAPI*)(HANDLE hDevice);
using PFNWGLDXREGISTEROBJECTNVPROC = HANDLE(WINAPI*)(HANDLE hDevice, void* dxObject, GLuint name, GLenum type, GLenum access);
using PFNWGLDXUNREGISTEROBJECTNVPROC = BOOL(WINAPI*)(HANDLE hDevice, HANDLE hObject);
using PFNWGLDXLOCKOBJECTSNVPROC = BOOL(WINAPI*)(HANDLE hDevice, GLint count, HANDLE* hObjects);
using PFNWGLDXUNLOCKOBJECTSNVPROC = BOOL(WINAPI*)(HANDLE hDevice, GLint count, HANDLE* hObjects);

constexpr GLenum WGL_ACCESS_READ_ONLY_NV = 0x0000;

struct WglDXProcs
{
    PFNWGLDXOPENDEVICENVPROC openDevice = nullptr;
    PFNWGLDXCLOSEDEVICENVPROC closeDevice = nullptr;
    PFNWGLDXREGISTEROBJECTNVPROC registerObject = nullptr;
    PFNWGLDXUNREGISTEROBJECTNVPROC unregisterObject = nullptr;
    PFNWGLDXLOCKOBJECTSNVPROC lockObjects = nullptr;
    PFNWGLDXUNLOCKOBJECTSNVPROC unlockObjects = nullptr;

    bool load()
    {
        openDevice = reinterpret_cast<PFNWGLDXOPENDEVICENVPROC>(wglGetProcAddress("wglDXOpenDeviceNV"));
        closeDevice = reinterpret_cast<PFNWGLDXCLOSEDEVICENVPROC>(wglGetProcAddress("wglDXCloseDeviceNV"));
        registerObject = reinterpret_cast<PFNWGLDXREGISTEROBJECTNVPROC>(wglGetProcAddress("wglDXRegisterObjectNV"));
        unregisterObject = reinterpret_cast<PFNWGLDXUNREGISTEROBJECTNVPROC>(wglGetProcAddress("wglDXUnregisterObjectNV"));
        lockObjects = reinterpret_cast<PFNWGLDXLOCKOBJECTSNVPROC>(wglGetProcAddress("wglDXLockObjectsNV"));
        unlockObjects = reinterpret_cast<PFNWGLDXUNLOCKOBJECTSNVPROC>(wglGetProcAddress("wglDXUnlockObjectsNV"));
        return openDevice && closeDevice && registerObject && unregisterObject && lockObjects && unlockObjects;
    }
};

WglDXProcs& getWglDXProcs()
{
    static WglDXProcs sProcs;
    static bool sLoaded = false;
    if (!sLoaded)
    {
        sLoaded = true;
        sProcs.load();
    }
    return sProcs;
}
} // namespace

WebView2MoapHost::WebView2MoapHost() = default;

WebView2MoapHost::~WebView2MoapHost()
{
    shutdown();
}

bool WebView2MoapHost::initInterop(uint32_t width, uint32_t height, uint32_t glTextureName)
{
    shutdown();

    if (width == 0 || height == 0 || glTextureName == 0)
    {
        return false;
    }

    auto& procs = getWglDXProcs();
    if (!procs.openDevice)
    {
        return false;
    }

    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        &featureLevel,
        1,
        D3D11_SDK_VERSION,
        &mD3DDevice,
        nullptr,
        &mD3DContext);
    if (FAILED(hr) || !mD3DDevice)
    {
        shutdown();
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

    if (FAILED(mD3DDevice->CreateTexture2D(&desc, nullptr, &mSharedTexture)) || !mSharedTexture)
    {
        shutdown();
        return false;
    }

    mWglDXDevice = procs.openDevice(mD3DDevice);
    if (!mWglDXDevice)
    {
        shutdown();
        return false;
    }

    mWglDXTexture = procs.registerObject(
        static_cast<HANDLE>(mWglDXDevice),
        mSharedTexture,
        glTextureName,
        GL_TEXTURE_2D,
        WGL_ACCESS_READ_ONLY_NV);
    if (!mWglDXTexture)
    {
        shutdown();
        return false;
    }

    mWidth = width;
    mHeight = height;
    mGLTextureName = glTextureName;
    mInteropReady = true;
    return true;
}

void WebView2MoapHost::shutdown()
{
    auto& procs = getWglDXProcs();
    if (mLockedForGL && procs.unlockObjects && mWglDXDevice && mWglDXTexture)
    {
        HANDLE h = static_cast<HANDLE>(mWglDXTexture);
        procs.unlockObjects(static_cast<HANDLE>(mWglDXDevice), 1, &h);
        mLockedForGL = false;
    }
    if (mWglDXDevice && mWglDXTexture && procs.unregisterObject)
    {
        procs.unregisterObject(static_cast<HANDLE>(mWglDXDevice), static_cast<HANDLE>(mWglDXTexture));
        mWglDXTexture = nullptr;
    }
    if (mWglDXDevice && procs.closeDevice)
    {
        procs.closeDevice(static_cast<HANDLE>(mWglDXDevice));
        mWglDXDevice = nullptr;
    }
    if (mSharedTexture)
    {
        mSharedTexture->Release();
        mSharedTexture = nullptr;
    }
    if (mD3DContext)
    {
        mD3DContext->Release();
        mD3DContext = nullptr;
    }
    if (mD3DDevice)
    {
        mD3DDevice->Release();
        mD3DDevice = nullptr;
    }
    mInteropReady = false;
    mWidth = 0;
    mHeight = 0;
    mGLTextureName = 0;
}

bool WebView2MoapHost::lockForGL()
{
    if (!mInteropReady || mLockedForGL)
    {
        return mLockedForGL;
    }
    auto& procs = getWglDXProcs();
    HANDLE h = static_cast<HANDLE>(mWglDXTexture);
    if (procs.lockObjects && procs.lockObjects(static_cast<HANDLE>(mWglDXDevice), 1, &h))
    {
        mLockedForGL = true;
        return true;
    }
    return false;
}

void WebView2MoapHost::unlockForGL()
{
    if (!mLockedForGL)
    {
        return;
    }
    auto& procs = getWglDXProcs();
    HANDLE h = static_cast<HANDLE>(mWglDXTexture);
    if (procs.unlockObjects)
    {
        procs.unlockObjects(static_cast<HANDLE>(mWglDXDevice), 1, &h);
    }
    mLockedForGL = false;
}

bool WebView2MoapHost::navigate(const std::string& /*url*/)
{
    // Wired to ICoreWebView2::Navigate once the WebView2 SDK is linked.
    return mInteropReady;
}

void WebView2MoapHost::resize(uint32_t width, uint32_t height)
{
    if (mInteropReady && (width != mWidth || height != mHeight) && mGLTextureName != 0)
    {
        initInterop(width, height, mGLTextureName);
    }
}

#endif // _WIN32
