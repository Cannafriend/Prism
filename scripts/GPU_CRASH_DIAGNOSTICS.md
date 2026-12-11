# Prism GPU & Crash Diagnostics

This document describes the two diagnostic mechanisms added to Prism for diagnosing OpenGL driver faults and Windows crashes.

---

## 1. OpenGL Debug Output (`PrismGLDebugOutput`)

### Why the existing `RenderDebugGLSession` (`gDebugGL`) was unsuitable
The legacy `gDebugGL` switch (`--debuggl` / `RenderDebugGLSession`) treats every `GL_DEBUG_SEVERITY_HIGH` driver callback as a fatal `LL_ERRS` abort and forces synchronous `glFinish` / error-checking overhead throughout rendering. It cannot be left on while reproducing an intermittent scene or shader crash.

### How `PrismGLDebugOutput` works
- **Debug setting**: `PrismGLDebugOutput` (Boolean, default `FALSE`, persisted in `settings.xml`, requires viewer restart).
- **Zero cost when `FALSE`**:
  - No `WGL_CONTEXT_DEBUG_BIT_ARB` / `SDL_GL_CONTEXT_DEBUG_FLAG` is requested during GL context creation.
  - `GL_DEBUG_OUTPUT` and `GL_DEBUG_OUTPUT_SYNCHRONOUS` are not enabled, and no debug callback is registered.
  - No runtime branches are added to draw hot paths.
- **When `TRUE`**:
  1. `LLAppViewer::initWindow()` reads `PrismGLDebugOutput` into `gGLDebugOutput` before creating the OpenGL context.
  2. `LLWindowWin32` / `LLWindowSDL` requests a debug OpenGL context (`WGL_CONTEXT_DEBUG_BIT_ARB` / `SDL_GL_CONTEXT_DEBUG_FLAG`) and logs `OpenGL core context created (debug)`.
  3. `LLRender::init()` enables `GL_DEBUG_OUTPUT` and `GL_DEBUG_OUTPUT_SYNCHRONOUS`, configures `glDebugMessageControl` to allow only `GL_DEBUG_SEVERITY_HIGH` and `GL_DEBUG_SEVERITY_MEDIUM` messages (filtering out `LOW` and `NOTIFICATION`), and installs `gl_debug_callback`.
  4. `gl_debug_callback` logs each message via `LL_WARNS("GLDebug")` with human-readable `source`, `type`, `severity`, numeric `id`, and `message` without halting the viewer.
  5. **Rate limiting**: Thread-safe sliding 5-second window capped at 5 identical `(source, type, id)` occurrences and 60 total messages per window, logging a suppression count when the window rolls over so driver spam cannot stall the viewer or bloat `Firestorm.log`.

### Usage
1. In-world: **Advanced -> Show Debug Settings -> `PrismGLDebugOutput`** -> set to `TRUE`, then restart Prism.
2. Reproduce the GPU issue and inspect `%APPDATA%\BellaFirestorm_x64\logs\Firestorm.log` for `[GLDebug]` entries.
3. Set `PrismGLDebugOutput` back to `FALSE` and restart when finished.

---

## 2. Why Crash Directories Had Only `static_debug_info.log` and No `.dmp`

Five compounding issues prevented minidumps from being written on Release builds:

1. **BugSplat disabled**: `USE_BUGSPLAT=OFF` leaves `LL_BUGSPLAT` undefined, compiling out BugSplat's out-of-process minidump handler.
2. **`LLWinDebug` compiled out in Release**: `LLAppViewerWin32` wrapped `LLWinDebug::instance()` in `#ifndef LL_RELEASE_FOR_DOWNLOAD`, disabling the native minidump handler in every release build.
3. **Hardcoded kill switch**: `llwindebug.cpp` contained `const bool enable_write_dump_file = false;` (disabled years ago when it was mistakenly hooked as a first-chance vectored exception handler instead of `SetUnhandledExceptionFilter`).
4. **Broken first-chance VEH in `llappviewerwin32.cpp`**: `qa_vectored_exception_handler` only matched 5 exception codes (omitting `0xc0000409`) and ran as a first-chance handler that cleared itself on handled exceptions before an actual crash occurred.
5. **Windows kernel `__fastfail` (`0xc0000409`) + WER exclusion**: NVIDIA's OpenGL driver (`nvoglv64.dll`) frequently terminates corrupted state via `__fastfail` (`int 0x29`, status `0xc0000409` / `STATUS_STACK_BUFFER_OVERRUN`). On Windows 10/11, the kernel bypasses **all** in-process SEH, VEH, and CRT exception handlers for `__fastfail` and hands termination directly to Windows Error Reporting (WER). Previously, `LLAppViewerWin32::disableWinErrorReporting()` called `WerAddExcludedApplication("firestorm-bin.exe", FALSE)`, actively telling Windows not to write a crash dump.

---

## 3. Two-Layer Minidump Architecture

### Layer A — In-Process SEH / CRT Minidumps (Automatic, Always On in Non-BugSplat Builds)
Implemented in `indra/newview/llwindebug.h`, `indra/newview/llwindebug.cpp`, and `indra/newview/llappviewerwin32.cpp`:
- Enabled in all Windows non-BugSplat builds (including `LL_RELEASE_FOR_DOWNLOAD`).
- Eagerly loads `dbghelp.dll` and caches the wide-character log directory (`%APPDATA%\BellaFirestorm_x64\logs`) at startup so crash handling performs zero heap allocations and no DLL loads during a fault.
- Hooks:
  - `SetUnhandledExceptionFilter` (last-chance SEH filter — ignores handled first-chance C++/driver exceptions)
  - `_set_invalid_parameter_handler`
  - `_set_purecall_handler`
  - `std::set_terminate`
- Writes the minidump from a dedicated 128 KB helper thread so even `STATUS_STACK_OVERFLOW` (`0xc00000fd`) produces a valid dump.
- Releases a 5 MB emergency reserve before writing to survive near-OOM crashes.
- Requests rich dump flags (`MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory`) with automatic fallback to `MiniDumpNormal`.
- Outputs to `%APPDATA%\BellaFirestorm_x64\logs\`:
  - `Prism_<tag>_YYYYMMDD_HHMMSS_<pid>.dmp`
  - `Prism_<tag>_YYYYMMDD_HHMMSS_<pid>.dmp.txt` (human-readable fault code, address, faulting module, RVA, and thread ID)

### Layer B — WER LocalDumps for Kernel `__fastfail` / `0xc0000409` Driver Crashes
1. `LLAppViewerWin32::disableWinErrorReporting()` no longer excludes `firestorm-bin.exe` from WER in non-BugSplat builds; instead it removes any stale exclusion via `WerRemoveExcludedApplication` and sets `WerSetFlags(WER_FAULT_REPORTING_NO_UI)` so WER collects dumps silently without blocking on modal dialogs.
2. At startup, Prism logs whether `HKLM\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\firestorm-bin.exe` is configured.
3. Because Prism installs per-user (`PrivilegesRequired=lowest`) and cannot write `HKLM` during installation, run the helper script once from an **Administrator** PowerShell to capture `nvoglv64.dll` `0xc0000409` fast-fail dumps:

```powershell
# Check current WER LocalDumps status (no admin required)
powershell -ExecutionPolicy Bypass -File scripts\enable_wer_localdumps.ps1 -Status

# Enable WER LocalDumps into %APPDATA%\BellaFirestorm_x64\logs (requires Admin)
powershell -ExecutionPolicy Bypass -File scripts\enable_wer_localdumps.ps1 -Enable

# Optional: include full process memory in WER dumps (larger files)
powershell -ExecutionPolicy Bypass -File scripts\enable_wer_localdumps.ps1 -Enable -FullMemory

# Remove WER LocalDumps configuration (requires Admin)
powershell -ExecutionPolicy Bypass -File scripts\enable_wer_localdumps.ps1 -Disable
```
