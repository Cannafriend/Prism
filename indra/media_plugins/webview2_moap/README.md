# WebView2 MOAP Proof-of-Concept

Standalone Windows x64 proof-of-concept for rendering in-world MOAP (Media on a Prim) screens with **Microsoft Edge WebView2** and sharing frames directly with OpenGL via **D3D11 + `WGL_NV_DX_interop2`**, eliminating CEF's per-paint full-frame CPU `memcpy` and `glTexSubImage2D` uploads.

## Status
- Branch: `feat/webview2-moap-poc` (branched from `master` at `b957478dea`).
- SDK wired in `CMakeLists.txt`: `tools/webview2/build/native/include/WebView2.h` + `WebView2LoaderStatic.lib`.
- Isolated D3D11 shared texture + `WGL_NV_DX_interop2` bridge implemented in `webview2_moap_host.h/.cpp`.
- Ready to hook into `LLViewerMediaImpl` behind a debug toggle (`PrismUseWebView2Moap`, default `FALSE`) for in-world MOAP playtesting.
