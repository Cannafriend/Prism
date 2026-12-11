param(
    [string]$AppVersion = "",
    [string]$AppFullVersion = "",
    [switch]$SyncOnly
)

$ErrorActionPreference = "Stop"

$repo = Split-Path -Parent $PSScriptRoot
$build = Join-Path $repo "build-vc180-64"
$nv = Join-Path $build "newview"
$dist = Join-Path $repo "release-dist"
$iss = Join-Path $repo "indra\newview\installers\windows\prism_setup.iss"

if ($AppVersion -eq "") {
    $verFile = Join-Path $repo "VERSION"
    if (Test-Path $verFile) {
        $AppVersion = (Get-Content $verFile -Raw).Trim()
    } else {
        $AppVersion = "0.1.0"
    }
}
if ($AppFullVersion -eq "") {
    $vvFile = Join-Path $nv "viewer_version.txt"
    if (Test-Path $vvFile) {
        $AppFullVersion = (Get-Content $vvFile -Raw).Trim()
    } else {
        $AppFullVersion = "$AppVersion.0"
    }
}

if (-not (Test-Path $dist)) { New-Item -ItemType Directory -Path $dist | Out-Null }

# Locate ISCC.exe
$iscc = @(
    (Join-Path $repo "tools\inno\ISCC.exe"),
    "C:\Program Files (x86)\Inno Setup 6\ISCC.exe",
    "C:\Program Files\Inno Setup 6\ISCC.exe",
    "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe"
) | Where-Object { Test-Path $_ } | Select-Object -First 1

if (-not $iscc) {
    throw "ISCC.exe not found. Install Inno Setup 6.3+ into tools\inno or Program Files."
}

$sw = [System.Diagnostics.Stopwatch]::StartNew()

Write-Host "[1/4] Syncing all GLSL shaders, settings.xml, and Release SDL3.dll into $nv..."
robocopy "$repo\indra\newview\app_settings\shaders" "$nv\app_settings\shaders" *.glsl /S /NFL /NDL /NJH /NJS /NC /NS | Out-Null
if ($LASTEXITCODE -ge 8) { throw "robocopy shaders failed with exit code $LASTEXITCODE" }
Copy-Item "$repo\indra\newview\app_settings\settings.xml" "$nv\app_settings\settings.xml" -Force
$relSdl = Join-Path $build "packages\lib\release\SDL3.dll"
if (Test-Path $relSdl) {
    Copy-Item $relSdl (Join-Path $nv "SDL3.dll") -Force
}

if ($SyncOnly) {
    Write-Host "SyncOnly complete."
    exit 0
}

Write-Host "[2/4] Building Inno Setup payload with ($iscc)..."
$payloadOut = Join-Path $env:TEMP "PrismPayload"
if (-not (Test-Path $payloadOut)) { New-Item -ItemType Directory -Path $payloadOut | Out-Null }
$payloadExe = Join-Path $payloadOut "Prism-$AppVersion-x64-Setup.exe"
if (Test-Path $payloadExe) { Remove-Item $payloadExe -Force }
& $iscc /Qp "/DAppVersion=$AppVersion" "/DAppFullVersion=$AppFullVersion" "/DSourceDir=$nv" "/DOutputDirPath=$payloadOut" $iss
if ($LASTEXITCODE -ne 0) { throw "ISCC.exe failed with exit code $LASTEXITCODE" }

# Wrap Inno payload inside PrismBootstrapper.exe (WebView2 1:1 UI + silent passthrough)
$bootstrapper = Join-Path $nv "PrismBootstrapper.exe"
$setupPath = Join-Path $dist "Prism-$AppVersion-x64-Setup.exe"
if (Test-Path $setupPath) { Remove-Item $setupPath -Force }
$bsBytes = [System.IO.File]::ReadAllBytes($bootstrapper)
$offset = [uint64]$bsBytes.Length
$outFs = [System.IO.File]::Create($setupPath)
try {
    $outFs.Write($bsBytes, 0, $bsBytes.Length)
    $inFs = [System.IO.File]::OpenRead($payloadExe)
    try { $inFs.CopyTo($outFs) } finally { $inFs.Dispose() }
    $offBytes = [System.BitConverter]::GetBytes($offset)
    $magicBytes = [System.Text.Encoding]::ASCII.GetBytes("PRISM001")
    $outFs.Write($offBytes, 0, 8)
    $outFs.Write($magicBytes, 0, 8)
} finally {
    $outFs.Dispose()
}
Remove-Item $payloadExe -Force -ErrorAction SilentlyContinue
$innoSec = [math]::Round($sw.Elapsed.TotalSeconds, 1)
Write-Host "      Inno Setup + WebView2 bootstrapper completed in ${innoSec}s."

Write-Host "[3/4] Updating Prism-$AppVersion-x64-Portable.zip..."
$zipPath = Join-Path $dist "Prism-$AppVersion-x64-Portable.zip"
$stage = Join-Path $env:TEMP "prism_portable_stage"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Path $stage | Out-Null

if (Test-Path $zipPath) {
    tar.exe -xf $zipPath -C $stage
    $inner = Get-ChildItem $stage -Directory | Select-Object -First 1
    $targetDir = if ($inner -and (Test-Path (Join-Path $inner.FullName "firestorm-bin.exe"))) { $inner.FullName } else { $stage }
    Copy-Item "$nv\firestorm-bin.exe" "$targetDir\firestorm-bin.exe" -Force
    robocopy "$nv\app_settings\shaders" "$targetDir\app_settings\shaders" *.glsl /S /NFL /NDL /NJH /NJS /NC /NS | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy portable shaders failed with exit code $LASTEXITCODE" }
    Copy-Item "$nv\app_settings\settings.xml" "$targetDir\app_settings\settings.xml" -Force
    Remove-Item $zipPath -Force
} else {
    robocopy $nv $stage /E /XD CMakeFiles /XF *.obj *.pdb *.nsi *.lib *.exp *.ilk *.log *.tlog *.idb *.recipe *Setup*.exe cmake_* CMakeLists.txt CTestTestfile.cmake Makefile *.cmake *.vcxproj* *.filters *.rule | Out-Null
}

Push-Location $stage
tar.exe -a -cf $zipPath *
Pop-Location
if ($LASTEXITCODE -ne 0) { throw "tar.exe zip failed with exit code $LASTEXITCODE" }
Remove-Item $stage -Recurse -Force

Write-Host "[4/4] Generating SHA256SUMS.txt and latest.json..."
& (Join-Path $PSScriptRoot "write_release_manifest.ps1") -AppVersion $AppVersion -DistDir $dist
if ($LASTEXITCODE -ne 0) { throw "write_release_manifest.ps1 failed with exit code $LASTEXITCODE" }

$sw.Stop()
Write-Host "Packaging complete in $([math]::Round($sw.Elapsed.TotalSeconds, 1))s!"
Get-ChildItem $dist | Format-Table Name, Length, LastWriteTime
