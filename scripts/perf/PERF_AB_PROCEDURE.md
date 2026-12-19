# Prism Performance A/B Measurement Procedure

## 1. Side-by-Side Executables
Both binaries are built with identical Release x64 Ninja flags (`-DUSE_AVX2=ON`, `-DUSE_OPENAL=ON`, `-DUSE_FMODSTUDIO=OFF`, `-DUSE_KDU=OFF`, `-DLL_TESTS=OFF`, VS2026 `/O2 /Ob2 /MD`):

- **Baseline (`backup-pre-review-fixes-2026-12-10`)**:
  `phoenix-firestorm\build-vc180-64-baseline\newview\firestorm-bin.exe`
- **Candidate (current `wip/modernization-2026-12`)**:
  `phoenix-firestorm\build-vc180-64\newview\firestorm-bin.exe`

## 2. Controlled Environment Rules (Must Match Across A and B)
1. Close background GPU-heavy apps (browsers with hardware video, OBS, overlays).
2. Use the **exact same user settings**, graphics preset, window resolution, and EEP environment (fixed night preset for Scenario 1; fixed midday/sunset preset for Scenarios 2–5).
3. Disable FPS limiters (`RenderMaxFPS = 0` / VSync OFF) so GPU/CPU frame times are not artificially clamped.
4. Launch each build with `--logperformance` so the viewer records per-frame FastTimers (`%APPDATA%\BellaFirestorm_x64\logs\performance.slp`) alongside OS telemetry:
   ```powershell
   # Baseline
   .\build-vc180-64-baseline\newview\firestorm-bin.exe --logperformance
   # Candidate
   .\build-vc180-64\newview\firestorm-bin.exe --logperformance
   ```
5. After logging in and teleporting to the test landmark, wait **30 seconds** for initial mesh/texture streaming to settle (except Scenario 5, which measures active streaming), then load the exact saved camera preset (Firestorm Camera Presets) so camera origin and look-at match to the millimeter.
6. Run `scripts\perf\perf_ab_capture.ps1` for **60 seconds** per scenario (it attaches read-only to the running `firestorm-bin.exe` PID without launching or killing it):
   ```powershell
   powershell -ExecutionPolicy Bypass -File scripts\perf\perf_ab_capture.ps1 -Label baseline -Scenario s1_256lights -DurationSeconds 60
   ```
   Optional: also capture PresentMon (`PresentMon.exe -process_name firestorm-bin.exe -timed 60 -output_file <capture_dir>\presentmon.csv`) for hardware-accurate `MsBetweenPresents` and `MsGPUActive`.
7. Compare each pair of captures:
   ```powershell
   python scripts\perf\perf_ab_compare.py perf_ab_captures\<baseline_dir> perf_ab_captures\<candidate_dir> --out perf_ab_captures\report_<scenario>.md
   ```

## 3. Five Targeted A/B Scenarios

### Scenario 1 — Main-Camera Fullscreen Light Pass (Up to 256 Enclosing Lights)
- **What changed**: Removed the 64-light cap on main-camera `sFullscreenLights` (16-light cap preserved for `gCubeSnapshot`).
- **Setup**: Night indoor club / lantern hall with > 64 overlapping local point lights; `RenderLocalLightCount = 256`; camera positioned inside the light volumes so lights take the fullscreen `gDeferredMultiLightProgram` path.
- **Metrics to check**: `Deferred Shading (mean/p95)`, `GPU 3D Engine Util`, `MsBetweenPresents` / `MsGPUActive` (or Tracy `fullscreen lights` zone).

### Scenario 2 — Unconditional Alpha-Pass Texture Binds (`bindDeferredShaderAlphaPass`)
- **What changed**: Removed `getCurrTexture()` guards around probe, light-func, and shadow binds in `bindDeferredShaderAlphaPass`.
- **Setup**: Scene rich in alpha-blended rigged hair, foliage, and glass. Capture 60 s with `RenderUseAlphaMDI = TRUE`, then repeat with `RenderUseAlphaMDI = FALSE` (maximizing per-face shader switches in `LLDrawPoolAlpha::renderAlpha`).
- **Metrics to check**: `Alpha Objects (mean/p95)`, `Total (mean/p95)`, `CPU Utilization`, Tracy `bindDeferredShaderAlphaPass` / `LLDrawPoolAlpha::renderAlpha`.

### Scenario 3 — Extra Rebinds From `ScopedDisableRiggedPreSkin`
- **What changed**: `ScopedDisableRiggedPreSkin` temporarily toggles pre-skinning off for rigged fallback draws (`lldrawpool.cpp` and `lldrawpoolalpha.cpp`).
- **Setup**: Crowded avatar hub (10+ avatars with mixed rigged mesh attachments, alpha hair, and non-MDI/texture-matrix faces). Run 60 s with `RenderComputePreSkinning = TRUE` on both baseline and candidate, plus a sanity check with `RenderComputePreSkinning = FALSE`.
- **Metrics to check**: `Render Geometry`, `Avatars`, `Alpha Objects`, `Total (mean/p95)`, Tracy `bindMegaArenaForDraw`.

### Scenario 4 — Lambda-Based Uniform Caching Overhead (`LLGLSLShader`)
- **What changed**: Consolidated uniform setters in `llglslshader.cpp` through `setCachedUniform` / `setCachedIntUniform` inline template helpers.
- **Setup**: High draw-call static + avatar region (high draw distance, many materials/textures) where CPU driver/uniform submission is prominent.
- **Metrics to check**: `Total (mean/p95)`, `Render Geometry`, `Render Materials`, `CPU Utilization`, Tracy `LLGLSLShader::uniform*` zones.

### Scenario 5 — Peak VRAM During Heavy Texture Streaming (7-Frame vs 1-Frame Delete Ring)
- **What changed**: `sFreeList` and `sBindlessFreeList` share an 8-frame ring (textures wait 7 frames before `glDeleteTextures` instead of 1 frame) to prevent NVIDIA bindless GPU page faults.
- **Setup**: Clear texture cache or start fresh on both builds; start the 60 s capture **before** teleporting rapidly across 3 dense shopping/event regions (20 s each, doing one full 360° camera spin right after each arrival). Keep `FSLimitTextureVRAMUsage` and `RenderMaxVRAMBudget` identical.
- **Metrics to check**: `Dedicated VRAM (peak & mean)`, `Board VRAM nvidia-smi (peak)`, `Shared VRAM (peak)`, `Process RAM Working Set (peak)`.

## 4. Optional Tracy Deep-Dive Build
If any scenario shows a > 5% frame/GPU regression and needs per-zone GPU/CPU isolation, reconfigure a temporary Tracy build (`-DUSE_TRACY=ON`), capture 60 s in Tracy Profiler, export CSV via `tracy-csvexport capture.tracy > tracy.csv`, and pass `--baseline-tracy` / `--candidate-tracy` to `perf_ab_compare.py`.
