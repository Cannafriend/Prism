param(
    [Parameter(Mandatory = $true)]
    [string]$Label,

    [Parameter(Mandatory = $true)]
    [string]$Scenario,

    [int]$DurationSeconds = 60,

    [int]$SampleIntervalMs = 250,

    [string]$OutRoot = "perf_ab_captures",

    [string]$LogsDir = "$env:APPDATA\BellaFirestorm_x64\logs"
)

$ErrorActionPreference = "Stop"

# Read-only attachment: NEVER launch or terminate firestorm-bin.exe.
$procs = @(Get-Process -Name "firestorm-bin" -ErrorAction SilentlyContinue)
if ($procs.Count -eq 0) {
    Write-Error "firestorm-bin.exe is not running. Launch the build under test, load the target scene/camera, then re-run this script."
    exit 1
}
if ($procs.Count -gt 1) {
    Write-Error "Multiple firestorm-bin.exe instances detected ($($procs.Id -join ', ')). Close extra instances so only one build is measured."
    exit 1
}

$proc = $procs[0]
$viewerPid = $proc.Id
$exePath = $proc.Path
$exeHash = if ($exePath -and (Test-Path $exePath)) { (Get-FileHash -Path $exePath -Algorithm SHA256).Hash } else { "" }

$timestamp = Get-Date -Format "yyyyMMdd_HHmmss"
$safeScenario = ($Scenario -replace '[^A-Za-z0-9_\-]', '_')
$safeLabel = ($Label -replace '[^A-Za-z0-9_\-]', '_')
$outDir = Join-Path $OutRoot "${timestamp}_${safeScenario}_${safeLabel}"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$slpPath = Join-Path $LogsDir "performance.slp"
$slpStartBytes = if (Test-Path $slpPath) { (Get-Item $slpPath).Length } else { 0 }

$hasNvidiaSmi = [bool](Get-Command "nvidia-smi" -ErrorAction SilentlyContinue)

Write-Host "Capturing $DurationSeconds s of A/B telemetry..."
Write-Host "  Label    : $Label"
Write-Host "  Scenario : $Scenario"
Write-Host "  PID      : $viewerPid"
Write-Host "  Exe      : $exePath"
Write-Host "  Output   : $outDir"
if (Test-Path $slpPath) {
    Write-Host "  SLP log  : $slpPath (start offset: $slpStartBytes bytes)"
} else {
    Write-Host "  SLP log  : not found (pass --logperformance to viewer for per-frame FastTimer breakdown)"
}

$csvPath = Join-Path $outDir "telemetry.csv"
"elapsed_s,ram_ws_mb,ram_peak_ws_mb,ram_private_mb,vram_dedicated_mb,vram_shared_mb,gpu_3d_util_pct,nvidia_gpu_util_pct,nvidia_vram_used_mb,nvidia_clock_mhz,nvidia_power_w,cpu_total_s" | Set-Content -Path $csvPath -Encoding UTF8

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$samples = 0

while ($sw.Elapsed.TotalSeconds -lt $DurationSeconds) {
    $loopStart = $sw.ElapsedMilliseconds
    $p = Get-Process -Id $viewerPid -ErrorAction SilentlyContinue
    if (-not $p) {
        Write-Warning "firestorm-bin.exe (PID $viewerPid) exited at $([math]::Round($sw.Elapsed.TotalSeconds, 2)) s."
        break
    }

    $ramWsMb = [math]::Round($p.WorkingSet64 / 1MB, 2)
    $ramPeakWsMb = [math]::Round($p.PeakWorkingSet64 / 1MB, 2)
    $ramPrivMb = [math]::Round($p.PrivateMemorySize64 / 1MB, 2)
    $cpuSec = [math]::Round($p.TotalProcessorTime.TotalSeconds, 4)

    $vramDedMb = 0.0
    $vramShrMb = 0.0
    try {
        $memSamples = (Get-Counter "\GPU Process Memory(pid_${viewerPid}_*)\Dedicated Usage", "\GPU Process Memory(pid_${viewerPid}_*)\Shared Usage" -ErrorAction Stop).CounterSamples
        foreach ($s in $memSamples) {
            if ($s.Path -like "*Dedicated Usage") { $vramDedMb += ($s.CookedValue / 1MB) }
            elseif ($s.Path -like "*Shared Usage") { $vramShrMb += ($s.CookedValue / 1MB) }
        }
    } catch { }
    $vramDedMb = [math]::Round($vramDedMb, 2)
    $vramShrMb = [math]::Round($vramShrMb, 2)

    $gpu3dPct = 0.0
    try {
        $engSamples = (Get-Counter "\GPU Engine(pid_${viewerPid}_*engtype_3D)\Utilization Percentage" -ErrorAction Stop).CounterSamples
        foreach ($s in $engSamples) {
            $gpu3dPct += $s.CookedValue
        }
    } catch { }
    $gpu3dPct = [math]::Round($gpu3dPct, 2)

    $nvUtil = ""
    $nvVram = ""
    $nvClk = ""
    $nvPwr = ""
    if ($hasNvidiaSmi) {
        try {
            $nvLine = (& nvidia-smi --query-gpu=utilization.gpu,memory.used,clocks.gr,power.draw --format=csv,noheader,nounits 2>$null | Select-Object -First 1)
            if ($nvLine) {
                $parts = $nvLine.Split(',') | ForEach-Object { $_.Trim() }
                if ($parts.Count -ge 4) {
                    $nvUtil = $parts[0]
                    $nvVram = $parts[1]
                    $nvClk  = $parts[2]
                    $nvPwr  = $parts[3]
                }
            }
        } catch { }
    }

    $elapsed = [math]::Round($sw.Elapsed.TotalSeconds, 3)
    "$elapsed,$ramWsMb,$ramPeakWsMb,$ramPrivMb,$vramDedMb,$vramShrMb,$gpu3dPct,$nvUtil,$nvVram,$nvClk,$nvPwr,$cpuSec" | Add-Content -Path $csvPath -Encoding UTF8
    $samples++

    $spent = $sw.ElapsedMilliseconds - $loopStart
    $sleepMs = $SampleIntervalMs - $spent
    if ($sleepMs -gt 10) {
        Start-Sleep -Milliseconds ([int]$sleepMs)
    }
}

$sw.Stop()

$slpEndBytes = 0
$slpWindowFile = ""
if (Test-Path $slpPath) {
    $slpEndBytes = (Get-Item $slpPath).Length
    if ($slpEndBytes -gt $slpStartBytes) {
        $slpWindowFile = Join-Path $outDir "performance_window.slp"
        $fs = [System.IO.File]::Open($slpPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        try {
            $fs.Seek($slpStartBytes, [System.IO.SeekOrigin]::Begin) | Out-Null
            $len = $slpEndBytes - $slpStartBytes
            $buf = New-Object byte[] 65536
            $outFs = [System.IO.File]::Create($slpWindowFile)
            try {
                $remaining = $len
                while ($remaining -gt 0) {
                    $toRead = [int][Math]::Min($buf.Length, $remaining)
                    $read = $fs.Read($buf, 0, $toRead)
                    if ($read -le 0) { break }
                    $outFs.Write($buf, 0, $read)
                    $remaining -= $read
                }
            } finally {
                $outFs.Dispose()
            }
        } finally {
            $fs.Dispose()
        }
    }
}

$meta = [ordered]@{
    label             = $Label
    scenario          = $Scenario
    captured_at_utc   = (Get-Date).ToUniversalTime().ToString("o")
    duration_target_s = $DurationSeconds
    duration_actual_s = [math]::Round($sw.Elapsed.TotalSeconds, 3)
    sample_count      = $samples
    pid               = $viewerPid
    exe_path          = $exePath
    exe_sha256        = $exeHash
    slp_source        = $slpPath
    slp_start_bytes   = $slpStartBytes
    slp_end_bytes     = $slpEndBytes
    slp_window_file   = $slpWindowFile
}
$meta | ConvertTo-Json -Depth 4 | Set-Content -Path (Join-Path $outDir "meta.json") -Encoding UTF8

Write-Host "Capture complete: $samples samples written to $outDir"
if ($slpWindowFile) {
    Write-Host "Captured FastTimer SLP slice: $((Get-Item $slpWindowFile).Length) bytes"
}
