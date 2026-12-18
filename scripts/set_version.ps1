param(
    [string]$Version = "",
    [switch]$SkipBootstrapperBuild
)

$ErrorActionPreference = "Stop"

$repo = Split-Path -Parent $PSScriptRoot
$verFile = Join-Path $repo "VERSION"

if ($Version -ne "") {
    if ($Version -notmatch '^\d+\.\d+\.\d+$') {
        throw "Version must be SemVer X.Y.Z (e.g. 0.1.1). Got: $Version"
    }
    Set-Content -Path $verFile -Value $Version -Encoding ASCII
}

if (-not (Test-Path $verFile)) {
    throw "VERSION file not found at $verFile"
}

$v = (Get-Content $verFile -Raw).Trim()
if ($v -notmatch '^\d+\.\d+\.\d+$') {
    throw "Invalid VERSION contents: '$v' (expected X.Y.Z)"
}

Write-Host "Syncing Prism version -> $v"

# 1. indra/newview/VIEWER_VERSION_FS.txt (CMake, Window Title Bar, About Prism, LLVersionInfo, PrismUpdater)
$fsVerPath = Join-Path $repo "indra\newview\VIEWER_VERSION_FS.txt"
Set-Content -Path $fsVerPath -Value $v -Encoding ASCII
Write-Host "  [ok] indra/newview/VIEWER_VERSION_FS.txt"

# 2. indra/newview/installers/windows/prism_setup.iss
$issPath = Join-Path $repo "indra\newview\installers\windows\prism_setup.iss"
$iss = Get-Content $issPath -Raw -Encoding UTF8
$iss = [regex]::Replace($iss, '#define AppVersion "\d+\.\d+\.\d+"', "#define AppVersion `"$v`"")
Set-Content -Path $issPath -Value $iss -NoNewline -Encoding UTF8
Write-Host "  [ok] indra/newview/installers/windows/prism_setup.iss"

# 3. indra/newview/installers/windows/bootstrapper/installer_ui.html, bootstrapper.rc, bootstrapper.manifest
$uiPath = Join-Path $repo "indra\newview\installers\windows\bootstrapper\installer_ui.html"
$ui = Get-Content $uiPath -Raw -Encoding UTF8
$ui = [regex]::Replace($ui, 'v\d+\.\d+\.\d+', "v$v")
$ui = [regex]::Replace($ui, 'Release \d+\.\d+\.\d+', "Release $v")
$ui = [regex]::Replace($ui, 'Prism \d+\.\d+\.\d+', "Prism $v")
Set-Content -Path $uiPath -Value $ui -NoNewline -Encoding UTF8
Write-Host "  [ok] indra/newview/installers/windows/bootstrapper/installer_ui.html"

$vComma = ($v -replace '\.', ',') + ",0"
$rcPath = Join-Path $repo "indra\newview\installers\windows\bootstrapper\bootstrapper.rc"
if (Test-Path $rcPath) {
    $rc = Get-Content $rcPath -Raw -Encoding UTF8
    $rc = [regex]::Replace($rc, 'FILEVERSION \d+,\d+,\d+,\d+', "FILEVERSION $vComma")
    $rc = [regex]::Replace($rc, 'PRODUCTVERSION \d+,\d+,\d+,\d+', "PRODUCTVERSION $vComma")
    $rc = [regex]::Replace($rc, '"FileVersion", "\d+\.\d+\.\d+\.\d+"', "`"FileVersion`", `"$v.0`"")
    $rc = [regex]::Replace($rc, '"ProductVersion", "\d+\.\d+\.\d+"', "`"ProductVersion`", `"$v`"")
    $rc = [regex]::Replace($rc, 'Prism-\d+\.\d+\.\d+-x64-Setup\.exe', "Prism-$v-x64-Setup.exe")
    [System.IO.File]::WriteAllText($rcPath, $rc, [System.Text.UTF8Encoding]::new($false))
    Write-Host "  [ok] indra/newview/installers/windows/bootstrapper/bootstrapper.rc"
}

$manifestPath = Join-Path $repo "indra\newview\installers\windows\bootstrapper\bootstrapper.manifest"
if (Test-Path $manifestPath) {
    $mf = Get-Content $manifestPath -Raw -Encoding UTF8
    $mf = [regex]::Replace($mf, 'version="\d+\.\d+\.\d+\.\d+"', "version=`"$v.0`"")
    Set-Content -Path $manifestPath -Value $mf -NoNewline -Encoding UTF8
    Write-Host "  [ok] indra/newview/installers/windows/bootstrapper/bootstrapper.manifest"
}

# 4. docs/login/index.html (fallback version strings)
$loginPath = Join-Path $repo "docs\login\index.html"
if (Test-Path $loginPath) {
    $login = Get-Content $loginPath -Raw -Encoding UTF8
    $login = [regex]::Replace($login, 'Prism \d+\.\d+\.\d+', "Prism $v")
    $login = [regex]::Replace($login, '"v\d+\.\d+\.\d+"', "`"v$v`"")
    Set-Content -Path $loginPath -Value $login -NoNewline -Encoding UTF8
    Write-Host "  [ok] docs/login/index.html"
}

# 5. README.md (release version & artifact filenames)
$readmePath = Join-Path $repo "README.md"
if (Test-Path $readmePath) {
    $readme = Get-Content $readmePath -Raw -Encoding UTF8
    $readme = [regex]::Replace($readme, 'Prism-\d+\.\d+\.\d+-x64-', "Prism-$v-x64-")
    $readme = [regex]::Replace($readme, 'v\d+\.\d+\.\d+', "v$v")
    $readme = [regex]::Replace($readme, 'Prism `\d+\.\d+\.\d+`', "Prism ``$v``")
    $readme = [regex]::Replace($readme, 'Prism \d+\.\d+\.\d+', "Prism $v")
    Set-Content -Path $readmePath -Value $readme -NoNewline -Encoding UTF8
    Write-Host "  [ok] README.md"
}

# 5b. build-vc180-64/newview/packages-info.txt (About Prism -> Licenses tab header)
$pkgInfoPath = Join-Path $repo "build-vc180-64\newview\packages-info.txt"
if (Test-Path $pkgInfoPath) {
    $pkgInfo = Get-Content $pkgInfoPath -Raw -Encoding UTF8
    $pkgInfo = [regex]::Replace($pkgInfo, 'Prism \d+\.\d+\.\d+(?:\.\d+)?', "Prism $v")
    Set-Content -Path $pkgInfoPath -Value $pkgInfo -NoNewline -Encoding UTF8
    Write-Host "  [ok] build-vc180-64/newview/packages-info.txt"
}

# 6. Recompile PrismBootstrapper.exe so embedded installer_ui.html has the new version
if (-not $SkipBootstrapperBuild) {
    $bs = Join-Path $repo "indra\newview\installers\windows\bootstrapper"
    $wv2 = Join-Path $repo "tools\webview2\build\native"
    $out = Join-Path $repo "build-vc180-64\newview\PrismBootstrapper.exe"
    if (Test-Path "$wv2\include\WebView2.h") {
        Write-Host "  [..] Rebuilding PrismBootstrapper.exe for v$v..."
        $buildCmd = "cd /d `"$bs`" && rc.exe /nologo /fo `"$bs\bootstrapper.res`" `"$bs\bootstrapper.rc`" && cl.exe /nologo /O2 /MT /EHsc /std:c++20 /I`"$wv2\include`" `"$bs\main.cpp`" `"$bs\bootstrapper.res`" `"$wv2\x64\WebView2LoaderStatic.lib`" /Fe:`"$out`" /link /SUBSYSTEM:WINDOWS"
        if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
            $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
            $vsPath = if (Test-Path $vswhere) { (& $vswhere -latest -property installationPath).Trim() } else { "C:\Program Files\Microsoft Visual Studio\18\Community" }
            $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
            $buildCmd = "call `"$vcvars`" >nul && $buildCmd"
        }
        cmd /c $buildCmd
        if ($LASTEXITCODE -ne 0) { throw "Failed to rebuild PrismBootstrapper.exe" }
        Remove-Item "$bs\main.obj","$bs\bootstrapper.res" -Force -ErrorAction SilentlyContinue
        Write-Host "  [ok] build-vc180-64/newview/PrismBootstrapper.exe"
    }
}

Write-Host "Done! Next: build firestorm-bin.exe and run scripts/package_inno.ps1."
