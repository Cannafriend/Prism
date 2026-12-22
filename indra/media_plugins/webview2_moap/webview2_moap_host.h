#pragma once

#if defined(_WIN32)

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class WebView2MoapHost
{
public:
    enum class MouseAction
    {
        Down,
        Up,
        Move,
        DoubleClick
    };

    enum class EventType
    {
        NavigateBegin,
        LocationChanged,
        NavigateComplete,
        TitleChanged,
        StatusTextChanged,
        ProgressChanged,
        CursorChanged,
        ExternalLinkNoFollow
    };

    struct HostEvent
    {
        EventType type = EventType::NavigateBegin;
        std::string text;
        int intValue = 0;
        bool canGoBack = false;
        bool canGoForward = false;
    };

    // Modifier bitmask matching Second Life MASK_* flags:
    // Shift = 0x01, Control = 0x02, Alt = 0x04
    static constexpr uint32_t kModShift = 0x01;
    static constexpr uint32_t kModControl = 0x02;
    static constexpr uint32_t kModAlt = 0x04;

    WebView2MoapHost();
    ~WebView2MoapHost();

    WebView2MoapHost(const WebView2MoapHost&) = delete;
    WebView2MoapHost& operator=(const WebView2MoapHost&) = delete;

    // Returns true if the Microsoft Edge WebView2 Runtime is installed on this OS.
    static bool isSupported();

    // Optional cache directory override (UTF-8). Must be set before first init().
    static void setCacheRootDir(const std::string& utf8CacheDir);

    // Initialize an offscreen WebView2 composition surface at (width x height).
    bool init(uint32_t width, uint32_t height, const std::string& userAgent, double zoomFactor);
    void shutdown();

    void resize(uint32_t width, uint32_t height);

    // Called on the OpenGL context thread. If WebView2 composited a new GPU frame,
    // blits it (with hardware Y-flip) into the bottom-left (mWidth x mHeight) region
    // of targetGlTex without CPU round-trips or synchronous glGet* driver stalls.
    // Returns true if a frame was blitted.
    bool hasPendingGLBlit(uint32_t targetGlTex, uint32_t targetTexWidth, uint32_t targetTexHeight) const;
    bool updateGLTexture(
        uint32_t targetGlTex,
        uint32_t targetTexWidth,
        uint32_t targetTexHeight,
        uint32_t restoreFbo = 0,
        uint32_t restoreTex2D = 0);

    // Drain async browser events onto the main viewer thread.
    void pollEvents(std::vector<HostEvent>& outEvents);

    // Navigation & scripting
    void navigate(const std::string& utf8Url);
    void reload(bool ignoreCache);
    void stop();
    void goBack();
    void goForward();
    void executeJavaScript(const std::string& utf8Code);
    void setZoomFactor(double factor);
    void setUserAgent(const std::string& utf8UserAgent);
    void clearCache();
    void clearCookies();

    // Spatial audio control [0.0f .. 1.0f]
    void setVolume(float volume);

    // Input forwarding (does not steal Win32 window focus from the viewer)
    void setFocus(bool focused);
    void sendMouseEvent(MouseAction action, int button, int x, int y, uint32_t modifiers);
    void sendScrollEvent(int x, int y, int clicksX, int clicksY, uint32_t modifiers);
    void sendKeyEvent(bool keyDown, uint32_t nativeMsg, uint32_t wParam, uint64_t lParam, uint32_t modifiers);
    void sendTextInput(const std::string& utf8Text, uint32_t modifiers);
    void editCommand(const std::string& command);

    bool isReady() const { return mInitialized; }
    bool hasCapturedFrame() const;
    uint32_t getWidth() const { return mWidth; }
    uint32_t getHeight() const { return mHeight; }

private:
    void releaseGLInterop();

    struct MoapSlot;
    std::shared_ptr<MoapSlot> mSlot;

    bool mInitialized = false;
    uint32_t mWidth = 0;
    uint32_t mHeight = 0;

    // OpenGL-thread-only interop handles for this slot's shared D3D11 texture
    uint32_t mInteropGLTex = 0;
    void* mWglDXTexture = nullptr;
    uint64_t mRegisteredTexGen = 0;
    uint32_t mLastBlittedTargetTex = 0;
    uint32_t mLastBlittedTargetW = 0;
    uint32_t mLastBlittedTargetH = 0;
    bool mFboValidated = false;
    int mLastMouseX = 0;
    int mLastMouseY = 0;
    uint32_t mPressedMouseButtons = 0;
    float mLastSentVolume = -1.0f;
};

#endif // _WIN32
