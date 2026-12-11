<#
.SYNOPSIS
    Inspect, enable, or disable Windows Error Reporting (WER) LocalDumps for firestorm-bin.exe.

.DESCRIPTION
    Windows 10/11 kernel fast-fail exceptions such as STATUS_STACK_BUFFER_OVERRUN (0xc0000409,
    raised via int 0x29 / __fastfail inside GPU drivers like nvoglv64.dll) bypass all in-process
    SEH/VEH/CRT exception handlers by design. Configuring WER LocalDumps in HKLM ensures Windows
    writes a minidump for those crashes directly into Prism's log directory.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\enable_wer_localdumps.ps1 -Status
.EXAMPLE
    # Run from an elevated (Administrator) PowerShell prompt:
    powershell -ExecutionPolicy Bypass -File scripts\enable_wer_localdumps.ps1 -Enable
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\enable_wer_localdumps.ps1 -Disable
#>
[CmdletBinding(DefaultParameterSetName = 'Status')]
param(
    [Parameter(ParameterSetName = 'Status')]
    [switch]$Status,

    [Parameter(ParameterSetName = 'Enable')]
    [switch]$Enable,

    [Parameter(ParameterSetName = 'Disable')]
    [switch]$Disable,

    [Parameter(ParameterSetName = 'Enable')]
    [string]$DumpFolder = '%APPDATA%\BellaFirestorm_x64\logs',

    [Parameter(ParameterSetName = 'Enable')]
    [ValidateRange(1, 50)]
    [int]$DumpCount = 5,

    [Parameter(ParameterSetName = 'Enable')]
    [switch]$FullMemory
)

$ErrorActionPreference = 'Stop'

$TargetExe    = 'firestorm-bin.exe'
$WerRootHklm  = 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting'
$LocalDumpKey = "$WerRootHklm\LocalDumps\$TargetExe"
$ExclHklm     = "$WerRootHklm\ExcludedApplications"
$ExclHkcu     = 'HKCU:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\ExcludedApplications'

# MINIDUMP_TYPE bitmask:
#   0x00000001 MiniDumpWithDataSegs
# | 0x00000004 MiniDumpWithHandleData
# | 0x00000020 MiniDumpWithUnloadedModules
# | 0x00000040 MiniDumpWithIndirectlyReferencedMemory
# | 0x00000800 MiniDumpWithFullMemoryInfo
# | 0x00001000 MiniDumpWithThreadInfo
$CustomDumpFlags = 0x00001865

function Test-IsAdministrator {
    $identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Show-Status {
    Write-Host "=== WER LocalDumps Status ($TargetExe) ==="

    $werDisabled = $null
    if (Test-Path $WerRootHklm) {
        $werProps = Get-ItemProperty -Path $WerRootHklm -ErrorAction SilentlyContinue
        if ($null -ne $werProps -and ($werProps.PSObject.Properties.Name -contains 'Disabled')) {
            $werDisabled = $werProps.Disabled
        }
    }
    if ($werDisabled -eq 1) {
        Write-Host "  [WARN] Global WER Disabled = 1 under $WerRootHklm"
    } else {
        Write-Host "  Global WER Disabled : 0 (active)"
    }

    foreach ($exclKey in @($ExclHkcu, $ExclHklm)) {
        if (Test-Path $exclKey) {
            $props = Get-ItemProperty -Path $exclKey -ErrorAction SilentlyContinue
            if ($null -ne $props -and ($props.PSObject.Properties.Name -contains $TargetExe)) {
                Write-Host "  [WARN] ExcludedApplications entry found in $exclKey ($TargetExe = $($props.$TargetExe))"
            }
        }
    }

    if (Test-Path $LocalDumpKey) {
        $regKey = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey("SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\$TargetExe")
        $rawFolder = $regKey.GetValue('DumpFolder', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        $expFolder = [Environment]::ExpandEnvironmentVariables([string]$rawFolder)
        $count     = $regKey.GetValue('DumpCount', $null)
        $dtype     = $regKey.GetValue('DumpType', $null)
        $cflags    = $regKey.GetValue('CustomDumpFlags', $null)
        $regKey.Close()

        Write-Host "  LocalDumps Key      : CONFIGURED ($LocalDumpKey)"
        Write-Host "  DumpFolder (raw)    : $rawFolder"
        Write-Host "  DumpFolder (exp)    : $expFolder"
        Write-Host "  DumpCount           : $count"
        Write-Host "  DumpType            : $dtype (0=Custom, 1=Mini, 2=Full)"
        if ($null -ne $cflags) {
            Write-Host ("  CustomDumpFlags     : 0x{0:X8}" -f [uint32]$cflags)
        }
    } else {
        Write-Host "  LocalDumps Key      : NOT CONFIGURED ($LocalDumpKey)"
        Write-Host "  Note                : Normal SEH/CRT crashes are still dumped in-process by Prism."
        Write-Host "                        To also capture kernel __fastfail / 0xc0000409 driver crashes,"
        Write-Host "                        run this script with -Enable from an Administrator PowerShell."
    }

    $defaultLogs = [Environment]::ExpandEnvironmentVariables('%APPDATA%\BellaFirestorm_x64\logs')
    if (Test-Path $defaultLogs) {
        $dumps = Get-ChildItem -Path $defaultLogs -Filter '*.dmp' -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 5
        Write-Host "  Recent .dmp in logs : $($dumps.Count)"
        foreach ($d in $dumps) {
            $mb = [math]::Round($d.Length / 1MB, 2)
            Write-Host "    - $($d.Name) ($mb MB, $($d.LastWriteTime))"
        }
    }
}

if ($Enable) {
    if (-not (Test-IsAdministrator)) {
        Write-Error "Enabling HKLM WER LocalDumps requires an Administrator PowerShell prompt.`nRun: Start-Process powershell -Verb RunAs -ArgumentList '-ExecutionPolicy Bypass -File `"$PSCommandPath`" -Enable'"
        exit 1
    }

    $expandedDir = [Environment]::ExpandEnvironmentVariables($DumpFolder)
    if (-not (Test-Path $expandedDir)) {
        New-Item -ItemType Directory -Path $expandedDir -Force | Out-Null
    }

    # Ensure key exists and write DumpFolder as REG_EXPAND_SZ (required for %APPDATA% expansion by WER)
    $subKey = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey("SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\$TargetExe")
    try {
        $subKey.SetValue('DumpFolder', $DumpFolder, [Microsoft.Win32.RegistryValueKind]::ExpandString)
        $subKey.SetValue('DumpCount', [int]$DumpCount, [Microsoft.Win32.RegistryValueKind]::DWord)
        if ($FullMemory) {
            $subKey.SetValue('DumpType', 2, [Microsoft.Win32.RegistryValueKind]::DWord)
            $subKey.DeleteValue('CustomDumpFlags', $false)
        } else {
            $subKey.SetValue('DumpType', 0, [Microsoft.Win32.RegistryValueKind]::DWord)
            $subKey.SetValue('CustomDumpFlags', [int]$CustomDumpFlags, [Microsoft.Win32.RegistryValueKind]::DWord)
        }
    } finally {
        $subKey.Close()
    }

    # Remove any stale ExcludedApplications entries left by older builds
    foreach ($exclKey in @($ExclHkcu, $ExclHklm)) {
        if (Test-Path $exclKey) {
            $props = Get-ItemProperty -Path $exclKey -ErrorAction SilentlyContinue
            if ($null -ne $props -and ($props.PSObject.Properties.Name -contains $TargetExe)) {
                Remove-ItemProperty -Path $exclKey -Name $TargetExe -Force
                Write-Host "Removed stale exclusion: $exclKey\$TargetExe"
            }
        }
    }

    Write-Host "WER LocalDumps enabled for $TargetExe."
    Show-Status
    exit 0
}

if ($Disable) {
    if (-not (Test-IsAdministrator)) {
        Write-Error "Disabling HKLM WER LocalDumps requires an Administrator PowerShell prompt."
        exit 1
    }
    if (Test-Path $LocalDumpKey) {
        Remove-Item -Path $LocalDumpKey -Recurse -Force
        Write-Host "Removed $LocalDumpKey."
    } else {
        Write-Host "$LocalDumpKey was not configured."
    }
    Show-Status
    exit 0
}

Show-Status
