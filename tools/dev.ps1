<#
.SYNOPSIS
    PF550_Z Unified Developer & Test Toolchain CLI

.DESCRIPTION
    Commands:
      setup       Create or repair tools\.venv and install requirements.txt
      build       Build firmware with NCS v2.9.3 (-Sim for boards/sim.conf, -Pristine for clean build)
      verify      Validate build\zephyr\zephyr.uf2 (S340 0x00031000, familyId 0xADA52840, <=752KB)
      flash       Wait for NICENANO UF2 drive, check S340 6.1.1, copy zephyr.uf2, optionally start monitor
      monitor     Start smart USB-C serial log monitor (auto-detect VID=0x2FE3, auto-reconnect, save logs/)
      test-ble    Run Windows PC BLE automated tri-identity verification (scan/gatt/data/concurrent/all)
      test-unit   Run offline pytest suite (tools\test_protocols.py)
      help        Show usage examples
#>

[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [ValidateSet("setup", "build", "verify", "flash", "monitor", "test-ble", "test-unit", "help")]
    [string]$Command = "help",

    # build options
    [switch]$Sim,
    [switch]$Pristine,

    # flash options
    [int]$WaitSeconds = 60,
    [switch]$NoMonitor,

    # monitor options
    [string]$Port = "",
    [string]$Filter = "",
    [string]$Cmd = "",
    [double]$Duration = 0,
    [switch]$NoLog,

    # test-ble options
    [ValidateSet("all", "scan", "gatt", "data", "concurrent")]
    [string]$Mode = "all",
    [ValidateSet("all", "pf550", "pm5", "ftms")]
    [string]$Target = "all",
    [double]$Seconds = 6.0
)

$ErrorActionPreference = "Stop"

$ToolsDir   = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot   = Split-Path -Parent $ToolsDir
$VenvDir    = Join-Path $ToolsDir ".venv"
$VenvPython = Join-Path $VenvDir "Scripts\python.exe"
$VenvPytest = Join-Path $VenvDir "Scripts\pytest.exe"
$ReqFile    = Join-Path $ToolsDir "requirements.txt"
$Uf2Path    = Join-Path $RepoRoot "build\zephyr\zephyr.uf2"
$LogsDir    = Join-Path $RepoRoot "logs"

$NrfUtil    = "C:\ncs\bin\nrfutil.exe"
$NcsDir     = "C:\ncs"
$NcsVersion = "v2.9.3"

function Write-Info([string]$Msg) { Write-Host "[dev] $Msg" -ForegroundColor Cyan }
function Write-Ok([string]$Msg)   { Write-Host "[OK]  $Msg" -ForegroundColor Green }
function Write-Warn([string]$Msg) { Write-Host "[WRN] $Msg" -ForegroundColor Yellow }
function Write-Err([string]$Msg)  { Write-Host "[ERR] $Msg" -ForegroundColor Red }

function Ensure-Venv {
    if (-not (Test-Path $VenvPython)) {
        Write-Err "Python venv not found at $VenvDir. Run '.\tools\dev.ps1 setup' first."
        exit 1
    }
}

function Invoke-Setup {
    $basePy = $null
    foreach ($cand in @("D:\Tools\Anaconda3\python.exe", "python", "py")) {
        try {
            $cmd = Get-Command $cand -ErrorAction SilentlyContinue
            if ($cmd) {
                $basePy = $cmd.Source
                break
            }
        } catch {}
    }
    if (-not $basePy) {
        Write-Err "No base Python 3 interpreter found to create venv."
        exit 1
    }
    if (-not (Test-Path $VenvPython)) {
        Write-Info "Creating venv at $VenvDir using $basePy..."
        & $basePy -m venv $VenvDir
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
    Write-Info "Installing dependencies from $ReqFile..."
    & $VenvPython -m pip install --upgrade pip
    & $VenvPython -m pip install -r $ReqFile
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    Write-Ok "Toolchain venv ready at $VenvDir"
}

function Invoke-Verify {
    if (-not (Test-Path $Uf2Path)) {
        Write-Err "UF2 not found: $Uf2Path (run '.\tools\dev.ps1 build' first)"
        exit 1
    }

    $bytes = [System.IO.File]::ReadAllBytes($Uf2Path)
    if ($bytes.Length -eq 0 -or ($bytes.Length % 512) -ne 0) {
        Write-Err "Invalid UF2 file size: $($bytes.Length) bytes (must be multiple of 512)"
        exit 1
    }

    $UF2_MAGIC0     = [Convert]::ToUInt32("0A324655", 16)
    $UF2_MAGIC1     = [Convert]::ToUInt32("9E5D5157", 16)
    $UF2_MAGIC_END  = [Convert]::ToUInt32("0AB16F30", 16)
    $UF2_FAMILY_NRF = [Convert]::ToUInt32("ADA52840", 16)
    $UF2_FLAG_FAM   = [Convert]::ToUInt32("00002000", 16)
    $S340_BASE_ADDR = [Convert]::ToUInt32("00031000", 16)

    $nBlocks = [int]($bytes.Length / 512)
    $minAddr = [uint32]::MaxValue
    $maxEnd  = [uint32]0
    $payload = [uint64]0

    for ($i = 0; $i -lt $nBlocks; $i++) {
        $off = $i * 512
        $m0        = [BitConverter]::ToUInt32($bytes, $off + 0)
        $m1        = [BitConverter]::ToUInt32($bytes, $off + 4)
        $flags     = [BitConverter]::ToUInt32($bytes, $off + 8)
        $addr      = [BitConverter]::ToUInt32($bytes, $off + 12)
        $pSize     = [BitConverter]::ToUInt32($bytes, $off + 16)
        $blkNo     = [BitConverter]::ToUInt32($bytes, $off + 20)
        $numBlocks = [BitConverter]::ToUInt32($bytes, $off + 24)
        $familyId  = [BitConverter]::ToUInt32($bytes, $off + 28)
        $mEnd      = [BitConverter]::ToUInt32($bytes, $off + 508)

        if ($m0 -ne $UF2_MAGIC0 -or $m1 -ne $UF2_MAGIC1 -or $mEnd -ne $UF2_MAGIC_END) {
            Write-Err ("Block {0} bad UF2 magic (0x{1:X8}/0x{2:X8}/0x{3:X8})" -f $i, $m0, $m1, $mEnd)
            exit 1
        }
        if (($flags -band $UF2_FLAG_FAM) -eq 0 -or $familyId -ne $UF2_FAMILY_NRF) {
            Write-Err ("Block {0} wrong familyId=0x{1:X8} (expected nRF52840 0xADA52840)" -f $i, $familyId)
            exit 1
        }
        if ($blkNo -ne $i -or $numBlocks -ne $nBlocks) {
            Write-Err "Block $i sequence mismatch (blkNo=$blkNo, numBlocks=$numBlocks/$nBlocks)"
            exit 1
        }
        if ($addr -lt $minAddr) { $minAddr = $addr }
        if (($addr + $pSize) -gt $maxEnd) { $maxEnd = $addr + $pSize }
        $payload += $pSize
    }

    if ($minAddr -ne $S340_BASE_ADDR) {
        Write-Err ("Wrong base address 0x{0:X8}! S340 6.1.1 requires 0x00031000." -f $minAddr)
        exit 1
    }

    $span = $maxEnd - $minAddr
    $maxSlot = 0x0009C000 # 624 KB (leaves 128 KB B1+B2 flight log + 28 KB A storage below UF2)
    if ($span -gt $maxSlot) {
        Write-Err ("Firmware span {0} bytes exceeds 624 KB app slot ({1} bytes)!" -f $span, $maxSlot)
        exit 1
    }

    $pct = [math]::Round(($span * 100.0) / $maxSlot, 2)
    $mtime = (Get-Item $Uf2Path).LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
    Write-Ok ("UF2 verified: {0} | blocks={1} | base=0x{2:X8} | end=0x{3:X8} | payload={4:N0} B | slot={5}% | built={6}" -f `
        (Split-Path -Leaf $Uf2Path), $nBlocks, $minAddr, $maxEnd, $payload, $pct, $mtime)
}

function Invoke-Build {
    if (-not (Test-Path $NrfUtil)) {
        Write-Err "nrfutil not found at $NrfUtil"
        exit 1
    }

    $ncsWorkspace = Join-Path $NcsDir $NcsVersion
    $buildDir = Join-Path $RepoRoot "build"
    $westArgs = @("west", "build", "-b", "nice_nano_v2", "--no-sysbuild", "-d", $buildDir, $RepoRoot)
    if ($Pristine) { $westArgs += @("-p", "always") }
    if ($Sim) {
        Write-Info "Building nice_nano_v2 (SIM mode: boards/sim.conf)..."
        $westArgs += @("--", "-DEXTRA_CONF_FILE=boards/sim.conf")
    } else {
        Write-Info "Building nice_nano_v2 (REAL rower passthrough mode)..."
    }

    Push-Location $ncsWorkspace
    try {
        & $NrfUtil sdk-manager toolchain launch --ncs-version $NcsVersion --install-dir $NcsDir -- @westArgs
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally {
        Pop-Location
    }
    Invoke-Verify
}

function Find-NiceNanoDrive {
    $drives = Get-PSDrive -PSProvider FileSystem | Where-Object { $_.Root -match "^[A-Z]:\\$" }
    foreach ($d in $drives) {
        $info = Join-Path $d.Root "INFO_UF2.TXT"
        if (Test-Path $info) {
            return @{ Root = $d.Root; InfoFile = $info }
        }
    }
    return $null
}

function Invoke-Flash {
    Invoke-Verify
    Write-Info "Waiting up to ${WaitSeconds}s for NICENANO UF2 drive (double-tap RST on nice!nano v2)..."

    $deadline = (Get-Date).AddSeconds($WaitSeconds)
    $found = $null
    while ((Get-Date) -lt $deadline) {
        $found = Find-NiceNanoDrive
        if ($found) { break }
        Start-Sleep -Milliseconds 500
    }
    if (-not $found) {
        Write-Err "Timed out waiting for UF2 bootloader drive."
        exit 1
    }

    $infoText = Get-Content $found.InfoFile -Raw
    Write-Info "Detected UF2 drive at $($found.Root):"
    ($infoText -split "`r?`n" | Where-Object { $_.Trim() -ne "" }) | ForEach-Object { Write-Host "      $_" -ForegroundColor DarkGray }

    if ($infoText -notmatch "S340") {
        Write-Warn "INFO_UF2.TXT does not mention S340! Aborting flash to protect bootloader."
        exit 1
    }

    $dst = Join-Path $found.Root "zephyr.uf2"
    Write-Info "Copying $Uf2Path -> $dst ..."
    Copy-Item -Path $Uf2Path -Destination $dst -Force
    Write-Ok "UF2 copied! Waiting for board to reboot..."
    Start-Sleep -Seconds 2

    if (-not $NoMonitor) {
        Invoke-Monitor
    }
}

function Invoke-Monitor {
    Ensure-Venv
    $pyArgs = @(Join-Path $ToolsDir "serial_monitor.py")
    if ($Port)       { $pyArgs += @("--port", $Port) }
    if ($Filter)     { $pyArgs += @("--filter", $Filter) }
    if ($Cmd)        { $pyArgs += @("--cmd", $Cmd) }
    if ($Duration -gt 0) { $pyArgs += @("--duration", "$Duration") }
    if ($NoLog)      { $pyArgs += @("--no-log") }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-TestBle {
    Ensure-Venv
    New-Item -ItemType Directory -Force -Path $LogsDir | Out-Null
    $stamp  = Get-Date -Format "yyyyMMdd_HHmmss"
    $report = Join-Path $LogsDir "ble_verify_${Mode}_${stamp}.json"
    Write-Info "Running PC BLE verifier (mode=$Mode, target=$Target, seconds=$Seconds)..."
    & $VenvPython (Join-Path $ToolsDir "ble_verify.py") `
        --mode $Mode --target $Target --seconds $Seconds --report $report
    exit $LASTEXITCODE
}

function Invoke-TestUnit {
    Ensure-Venv
    Write-Info "Running offline protocol & UF2 unit tests..."
    & $VenvPytest -v (Join-Path $ToolsDir "test_protocols.py")
    exit $LASTEXITCODE
}

function Show-Help {
    Write-Host @"
PF550_Z Developer & Testing Toolchain (tools\dev.ps1)

Usage:
  .\tools\dev.ps1 setup                          Create/update tools\.venv
  .\tools\dev.ps1 test-unit                      Run offline protocol + UF2 unit tests (pytest)
  .\tools\dev.ps1 verify                         Verify build\zephyr\zephyr.uf2 (S340 base & familyId)
  .\tools\dev.ps1 build [-Sim] [-Pristine]       Build firmware via NCS v2.9.3 & auto-verify UF2
  .\tools\dev.ps1 flash [-WaitSeconds 60] [-NoMonitor]
                                                 Auto-detect NICENANO drive, flash UF2, open monitor
  .\tools\dev.ps1 monitor [-Port COM12] [-Filter "STAT|ERR"] [-Duration 30]
                                                 Smart USB-C serial monitor (auto-reconnect + logs/)
  .\tools\dev.ps1 test-ble [-Mode all|scan|gatt|data|concurrent] [-Target all|pf550|pm5|ftms] [-Seconds 6]
                                                 Automated Windows PC BLE tri-identity verification
"@ -ForegroundColor White
}

switch ($Command) {
    "setup"     { Invoke-Setup }
    "build"     { Invoke-Build }
    "verify"    { Invoke-Verify }
    "flash"     { Invoke-Flash }
    "monitor"   { Invoke-Monitor }
    "test-ble"  { Invoke-TestBle }
    "test-unit" { Invoke-TestUnit }
    default     { Show-Help }
}
