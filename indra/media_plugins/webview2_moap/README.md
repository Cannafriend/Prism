# WebView2 MOAP Proof-of-Concept

Standalone Windows x64 proof-of-concept for rendering in-world MOAP (Media on a Prim) screens with **Microsoft Edge WebView2** and sharing frames directly with OpenGL via **D3D11 + `WGL_NV_DX_interop2`**, eliminating CEF's per-paint full-frame CPU `memcpy` and `glTexSubImage2D` uploads.

## Scope
- Branch: `feat/webview2-moap-poc` (branched from `master` at `b957478dea`).
- Target: In-world MOAP screens only (HUDs, search, and login screen remain on CEF until parity is verified).
- Rendering path:
  1. D3D11 shared texture (`ID3D11Texture2D`) sized to the MOAP surface.
  2. OpenGL interop via `wglDXOpenDeviceNV` / `wglDXRegisterObjectNV` / `wglDXLockObjectsNV`.
  3. Zero CPU round-trip per frame once wired to WebView2 composition/capture.
- Automatic fallback: if `WGL_NV_DX_interop2` or WebView2 Runtime is unavailable, caller falls back to existing CEF/Dullahan path.

## Next Steps
1. Wire `Microsoft.Web.WebView2` NuGet SDK (`WebView2.h`, `WebView2LoaderStatic.lib` or `WebView2Loader.dll`).
2. Add WebView2 environment/controller creation using `CreateCoreWebView2EnvironmentWithOptions` + `CreateCoreWebView2CompositionController`.
3. Connect visual/frame output to the D3D11 shared texture and test on a single in-world MOAP prim behind a debug setting.
