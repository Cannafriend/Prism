#pragma once

#if defined(_WIN32)

#include <cstdint>
#include <string>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

/**
 * Standalone D3D11 <-> OpenGL interop surface + WebView2 MOAP host skeleton.
 * Keeps all Windows/D3D11/WGL_NV_DX_interop2 state isolated from core viewer code
 * so in-world MOAP screens can be tested independently with zero risk to CEF.
 */
class WebView2MoapHost
{
public:
    WebView2MoapHost();
    ~WebView2MoapHost();

    WebView2MoapHost(const WebView2MoapHost&) = delete;
    WebView2MoapHost& operator=(const WebView2MoapHost&) = delete;

    // Initialize D3D11 device + WGL_NV_DX_interop2 bridge on the active OpenGL context thread.
    bool initInterop(uint32_t width, uint32_t height, uint32_t glTextureName);
    void shutdown();

    // Lock/unlock the shared texture for OpenGL sampling during the render pass.
    bool lockForGL();
    void unlockForGL();

    // Navigation API (wired to WebView2 in next milestone).
    bool navigate(const std::string& url);
    void resize(uint32_t width, uint32_t height);

    bool isInteropReady() const { return mInteropReady; }
    uint32_t getWidth() const { return mWidth; }
    uint32_t getHeight() const { return mHeight; }

private:
    bool mInteropReady = false;
    bool mLockedForGL = false;
    uint32_t mWidth = 0;
    uint32_t mHeight = 0;
    uint32_t mGLTextureName = 0;

    ID3D11Device* mD3DDevice = nullptr;
    ID3D11DeviceContext* mD3DContext = nullptr;
    ID3D11Texture2D* mSharedTexture = nullptr;

    void* mWglDXDevice = nullptr;
    void* mWglDXTexture = nullptr;
};

#endif // _WIN32
