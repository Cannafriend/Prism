param(
    [string]$AppVersion = "",
    [string]$DistDir = ""
)

$ErrorActionPreference = "Stop"

$repo = Split-Path -Parent $PSScriptRoot
if ($AppVersion -eq "") {
    $verFile = Join-Path $repo "VERSION"
    if (-not (Test-Path $verFile)) { throw "VERSION file not found at $verFile" }
    $AppVersion = (Get-Content $verFile -Raw).Trim()
}
if ($DistDir -eq "") {
    $DistDir = Join-Path $repo "release-dist"
}

$setupName = "Prism-$AppVersion-x64-Setup.exe"
$portableName = "Prism-$AppVersion-x64-Portable.zip"
$setupPath = Join-Path $DistDir $setupName
$zipPath = Join-Path $DistDir $portableName

if (-not (Test-Path $setupPath)) { throw "Missing $setupPath" }
if (-not (Test-Path $zipPath)) { throw "Missing $zipPath" }

$h1 = (Get-FileHash $setupPath -Algorithm SHA256).Hash.ToLower()
$h2 = (Get-FileHash $zipPath -Algorithm SHA256).Hash.ToLower()

@("$h1  $setupName", "$h2  $portableName") | Set-Content (Join-Path $DistDir "SHA256SUMS.txt") -Encoding ASCII

$latest = [ordered]@{
    version           = $AppVersion
    setup_url         = "https://github.com/bella-by-design/Prism/releases/download/$AppVersion/$setupName"
    sha256            = $h1
    release_notes_url = "https://github.com/bella-by-design/Prism/releases/tag/$AppVersion"
}
$latest | ConvertTo-Json -Depth 4 | Set-Content (Join-Path $DistDir "latest.json") -Encoding UTF8

Get-Content (Join-Path $DistDir "SHA256SUMS.txt")
