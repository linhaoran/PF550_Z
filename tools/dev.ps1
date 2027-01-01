<#
.SYNOPSIS
    PF550_Z Unified Developer, Release & Dual-Board Toolchain CLI

.DESCRIPTION
    Commands:
      setup       Create or repair tools\.venv and install requirements.txt
      build       Build firmware with NCS v2.9.3 (-Sim for boards/sim.conf, -Pristine for clean build)
      verify      Validate a UF2 image (S340 0x00031000, familyId 0xADA52840, <=624KB)
      board       Inspect currently connected board role (DEV/PROD) or register serial (-Register dev|prod)
      release     Build, test, archive verified UF2 to releases/vX.Y.Z/, and create annotated git tag
      releases    List all archived local releases in releases/
      flash       Flash UF2 with dual-board safety guard (-Target auto|dev|prod, -Version vX.Y.Z|latest, -Force)
      monitor     Start smart USB-C serial log monitor (auto-detect VID=0x2FE3, auto-reconnect, save logs/)
      studio      Start unified PF550_Z Studio Web App (tools/pf550_studio.html, default #lab)
      lab         Open PF550_Z Studio directly on Force Curve Lab tab (#lab)
      coach       Open PF550_Z Studio directly on AI Rowing Coach tab (#coach)
      sync-coach  Rebuild local coach_reports index and mirror reports to Google Drive coach_reports/
      sync-raw    Scan Drive/local raw pf550_*.json exports, extract missing reports/briefs, and mirror to Drive
      daily-sync  One-click 4-stage catch-up: wellness -> sync-raw -> sport-sync -> mirror & agy-queue reconcile
      pull        Pull offline COACH/DEBUG sessions from nRF52840 USB or BLE (PF550-Sync) into coach_reports/
      wellness      Sync recent 14d Intervals.icu & Garmin load/recovery into logs/wellness_context.json
      wellness-init Backfill multi-year Intervals.icu & Garmin history into logs/wellness_history.json + baseline
      sport-list    List recent Cycling/Running/Swimming/Rowing activities from Intervals.icu / Garmin
      sport-extract Extract deterministic Cycling/Running/Swimming report from API or local .FIT file
      sport-sync    Batch-extract missing recent multi-sport workouts from API into coach_reports/ & briefs
      sport-overall Extract holistic multi-sport & recovery period review (default 14d) into coach_reports/
      ai-brief      Build compact ~5-8KB AI-ready brief JSON from a coach report (logs/ai_brief_*.json)
      ai-merge      Merge AI coach JSON (from clipboard or -AiFile) into a report and sync to Google Drive
      review-prep   One-shot rowing review prep: sync fresh Drive wellness + extract report & ai_brief
      review-finish One-shot review finish: merge AI dual-edition JSON, rebuild index, sync Drive & agy_queue
      agy-queue     Consume/reconcile Drive agy_queue.json (list/extract/sync/done) for local AGY reviews
      doctor        Run read-only full-stack health check (git/toolchain/UF2/venv/secrets/Drive/clasp)
      gas           Manage Google Apps Script projects via clasp (status/login/bind/push/deploy/deployments/open)
      test-ble    Run Windows PC BLE automated tri-identity verification (scan/gatt/data/concurrent/all)
      test-unit   Run offline pytest suite (tools\test_protocols.py)
      help        Show usage examples
#>

[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [ValidateSet("setup", "build", "verify", "board", "release", "releases", "flash", "monitor", "studio", "lab", "coach", "sync-coach", "sync-raw", "daily-sync", "pull", "wellness", "wellness-init", "sport-list", "sport-extract", "sport-sync", "sport-overall", "ai-brief", "ai-merge", "review-prep", "review-finish", "agy-queue", "doctor", "gas", "test-ble", "test-unit", "help")]
    [string]$Command = "help",

    # build / release options
    [switch]$Sim,
    [switch]$Pristine,
    [ValidateSet("debug", "coach")]
    [string]$LogProfile = "coach",
    [string]$Version = "",
    [switch]$AllowDirty,
    [switch]$NoTag,
    [string]$Uf2File = "",

    # pull options
    [int]$SessionId = 0,
    [string]$OutDir = "",
    [switch]$Ble,
    [int]$Events = 0,
    [switch]$AutoHold,
    [string]$ClearTarget = "",
    [switch]$Sys,
    [switch]$Flush,
    [switch]$Cfg,
    [string]$CfgSet = "",
    [switch]$CfgReset,
    [string]$ScanPattern = "",
    [switch]$NoPull,

    # board registry options
    [ValidateSet("", "dev", "prod")]
    [string]$Register = "",

    # flash options
    [ValidateSet("auto", "dev", "prod")]
    [string]$Target = "auto",
    [switch]$Force,
    [int]$WaitSeconds = 60,
    [switch]$NoMonitor,

    # monitor options
    [string]$Port = "",
    [string]$Filter = "",
    [string]$Cmd = "",
    [double]$Duration = 0,
    [switch]$NoLog,

    # lab options
    [int]$LabPort = 8765,
    [switch]$NoBrowser,

    # wellness sync / init & multi-sport coach options
    [int]$Days = 14,
    [int]$Years = 5,
    [int]$GarminWellnessDays = 90,
    [ValidateSet("all", "intervals", "garmin")]
    [string]$Source = "all",
    [ValidateSet("all", "auto", "cycling", "running", "swimming", "rowing", "other", "overall")]
    [string]$Sport = "all",
    [string]$ActivityId = "",
    [string]$FitFile = "",
    [switch]$Latest,

    # ai-brief / ai-merge / review-prep / review-finish / agy-queue options
    [string]$RawFile = "",
    [string]$LogFile = "",
    [string]$ReportFile = "",
    [string]$ReportId = "",
    [string]$AiFile = "",
    [switch]$Copy,
    [switch]$Pretty,
    [switch]$NoSync,
    [ValidateSet("list", "extract", "sync", "done")]
    [string]$QueueAction = "list",
    [string]$QueueFile = "",
    [switch]$Reset,
    [switch]$Strict,
    [switch]$Status,
    [switch]$Summary,

    # gas (clasp) options
    [ValidateSet("status", "login", "bind", "push", "deploy", "deployments", "open")]
    [string]$GasAction = "status",
    [ValidateSet("coach", "upload")]
    [string]$GasTarget = "coach",
    [string]$ScriptId = "",
    [string]$DeploymentId = "",
    [string]$Message = "",

    # test-ble options
    [ValidateSet("all", "scan", "gatt", "data", "concurrent")]
    [string]$Mode = "all",
    [ValidateSet("all", "pf550", "pm5", "ftms", "sync")]
    [string]$BleTarget = "all",
    [double]$Seconds = 6.0
)

$ErrorActionPreference = "Stop"

$ToolsDir     = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot     = Split-Path -Parent $ToolsDir
$VenvDir      = Join-Path $ToolsDir ".venv"
$VenvPython   = Join-Path $VenvDir "Scripts\python.exe"
$VenvPytest   = Join-Path $VenvDir "Scripts\pytest.exe"
$ReqFile      = Join-Path $ToolsDir "requirements.txt"
$Uf2Path      = Join-Path $RepoRoot "build\zephyr\zephyr.uf2"
$LogsDir      = Join-Path $RepoRoot "logs"
$ReleasesDir  = Join-Path $RepoRoot "releases"
$VersionFile  = Join-Path $RepoRoot "VERSION"
$RegistryFile = Join-Path $RepoRoot "boards\boards.json"
$HistoryFile  = Join-Path $LogsDir "board_flash_history.json"

$NrfUtil      = "C:\ncs\bin\nrfutil.exe"
$NcsDir       = "C:\ncs"
$NcsVersion   = "v2.9.3"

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

function Get-GitInfo {
    $info = @{ Available = $false; Branch = "unknown"; Sha = "nogit"; Dirty = $false }
    try {
        $br = (& git -C $RepoRoot rev-parse --abbrev-ref HEAD 2>$null)
        if ($LASTEXITCODE -eq 0 -and $br) {
            $sha = (& git -C $RepoRoot rev-parse --short HEAD 2>$null).Trim()
            $porc = (& git -C $RepoRoot status --porcelain --untracked-files=no 2>$null)
            $info.Available = $true
            $info.Branch = $br.Trim()
            $info.Sha = $sha
            $info.Dirty = [bool]($porc -and ($porc -join "").Trim().Length -gt 0)
        }
    } catch {}
    return $info
}

function Get-RepoVersion {
    if (-not (Test-Path $VersionFile)) { return "0.0.0" }
    $raw = Get-Content $VersionFile -Raw
    if ($raw -match 'VERSION_MAJOR\s*=\s*(\d+)') {
        $maj = $Matches[1]
        $min = if ($raw -match 'VERSION_MINOR\s*=\s*(\d+)') { $Matches[1] } else { "0" }
        $pat = if ($raw -match 'PATCHLEVEL\s*=\s*(\d+)') { $Matches[1] } else { "0" }
        $ext = if ($raw -match '(?m)^EXTRAVERSION\s*=\s*([^\r\n#]+)') { $Matches[1].Trim() } else { "" }
        if ($ext) { return "${maj}.${min}.${pat}-${ext}" }
        return "${maj}.${min}.${pat}"
    }
    return $raw.Trim()
}

function Get-FileSha256([string]$Path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $stream = [System.IO.File]::OpenRead($Path)
        try {
            $hash = $sha.ComputeHash($stream)
            return ([BitConverter]::ToString($hash) -replace '-', '').ToUpperInvariant()
        } finally {
            $stream.Dispose()
        }
    } finally {
        $sha.Dispose()
    }
}

function Load-BoardRegistry {
    if (-not (Test-Path $RegistryFile)) {
        return @{
            boards = @{
                dev  = @{ role = "dev";  label = "DEV Board";  serial = ""; bootloader = "S340 6.1.1"; allow_dev_build = $true;  notes = "" }
                prod = @{ role = "prod"; label = "PROD Board"; serial = ""; bootloader = "S340 6.1.1"; allow_dev_build = $false; notes = "" }
            }
        }
    }
    return (Get-Content $RegistryFile -Raw -Encoding UTF8 | ConvertFrom-Json)
}

function Resolve-BoardRole([string]$Serial) {
    if (-not $Serial) { return $null }
    $reg = Load-BoardRegistry
    foreach ($role in @("dev", "prod")) {
        $entry = $reg.boards.$role
        if ($entry -and $entry.serial -and ($entry.serial.ToUpperInvariant() -eq $Serial.ToUpperInvariant())) {
            return $entry
        }
    }
    return $null
}

function Get-ConnectedUf2Serials {
    $serials = @()
    try {
        $devs = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
            $_.InstanceId -match '^USB\\VID_239A&PID_00B3\\([0-9A-Fa-f]{8,24})$'
        }
        foreach ($d in $devs) {
            if ($d.InstanceId -match '^USB\\VID_239A&PID_00B3\\([0-9A-Fa-f]{8,24})$') {
                $s = $Matches[1].ToUpperInvariant()
                if ($serials -notcontains $s) { $serials += $s }
            }
        }
    } catch {}
    return $serials
}

function Get-RuntimeBoardInfo {
    $res = @{ Connected = $false; Serial = ""; FwLine = ""; Raw = "" }
    if (-not (Test-Path $VenvPython)) { return $res }
    try {
        $pyArgs = @(Join-Path $ToolsDir "serial_monitor.py")
        if ($Port) { $pyArgs += @("--port", $Port) }
        $pyArgs += @("--cmd", "pf ver", "--duration", "2.5", "--no-log", "--no-color")
        $out = (& $VenvPython @pyArgs 2>&1) -join "`n"
        $res.Raw = $out
        if ($out -match 'HW-ID:\s*([0-9A-Fa-f]{16})') {
            $res.Connected = $true
            $res.Serial = $Matches[1].ToUpperInvariant()
        }
        if ($out -match '(FW\s*:\s*[^\r\n]+)') {
            $res.FwLine = $Matches[1].Trim()
        }
    } catch {}
    return $res
}

function Record-FlashHistory([string]$Serial, [string]$Role, [string]$SourceKind, [string]$VerLabel, [string]$Sha256) {
    try {
        New-Item -ItemType Directory -Force -Path $LogsDir | Out-Null
        $items = @()
        if (Test-Path $HistoryFile) {
            $loaded = Get-Content $HistoryFile -Raw -Encoding UTF8 | ConvertFrom-Json
            if ($loaded -is [System.Array]) { $items = @($loaded) } elseif ($loaded) { $items = @($loaded) }
        }
        $items += [PSCustomObject]@{
            timestamp = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
            serial    = $Serial
            role      = $Role
            source    = $SourceKind
            version   = $VerLabel
            sha256    = $Sha256
        }
        if ($items.Count -gt 50) { $items = $items[($items.Count - 50)..($items.Count - 1)] }
        $items | ConvertTo-Json -Depth 4 | Set-Content -Path $HistoryFile -Encoding UTF8
    } catch {
        Write-Warn "Could not update flash history: $_"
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

function Invoke-Verify([string]$TargetUf2 = "") {
    $path = if ($TargetUf2) { $TargetUf2 } elseif ($Uf2File) { $Uf2File } else { $Uf2Path }
    if (-not (Test-Path $path)) {
        Write-Err "UF2 not found: $path (run '.\tools\dev.ps1 build' first)"
        exit 1
    }

    $bytes = [System.IO.File]::ReadAllBytes($path)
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
    $mtime = (Get-Item $path).LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
    Write-Ok ("UF2 verified: {0} | blocks={1} | base=0x{2:X8} | end=0x{3:X8} | payload={4:N0} B | slot={5}% | built={6}" -f `
        (Split-Path -Leaf $path), $nBlocks, $minAddr, $maxEnd, $payload, $pct, $mtime)

    return @{
        Path    = $path
        Blocks  = $nBlocks
        Base    = ("0x{0:X8}" -f $minAddr)
        End     = ("0x{0:X8}" -f $maxEnd)
        Payload = $payload
        SlotPct = $pct
        Built   = $mtime
    }
}

function Invoke-Build([switch]$ForceReconfigure) {
    if (-not (Test-Path $NrfUtil)) {
        Write-Err "nrfutil not found at $NrfUtil"
        exit 1
    }

    $ver = Get-RepoVersion
    $git = Get-GitInfo
    $dirtyTag = if ($git.Dirty) { "-dirty" } else { "" }
    Write-Info ("Building PF550_Z v{0} [profile={1}] (branch={2}, git={3}{4})" -f $ver, $LogProfile.ToUpperInvariant(), $git.Branch, $git.Sha, $dirtyTag)

    $ncsWorkspace = Join-Path $NcsDir $NcsVersion
    $buildTag = if ($Sim) { "${LogProfile}_sim" } else { $LogProfile }
    $profileBuildDir = Join-Path $RepoRoot "build_$buildTag"
    $extraConfs = @("boards/log_$LogProfile.conf")
    if ($Sim) {
        $extraConfs += "boards/sim.conf"
        Write-Info "Mode: SIM + LogProfile=$($LogProfile.ToUpperInvariant()) (dir=build_$buildTag, conf=$($extraConfs -join ';'))"
    } else {
        Write-Info "Mode: REAL rower passthrough + LogProfile=$($LogProfile.ToUpperInvariant()) (dir=build_$buildTag, conf=$($extraConfs -join ';'))"
    }

    $extraConfStr = $extraConfs -join ";"
    $ninjaFile = Join-Path $profileBuildDir "build.ninja"
    $cacheFile = Join-Path $profileBuildDir "CMakeCache.txt"
    $canFastIncremental = $false
    if (-not $Pristine -and -not $ForceReconfigure -and (Test-Path $ninjaFile) -and (Test-Path $cacheFile)) {
        $cacheLine = Select-String -Path $cacheFile -Pattern '^EXTRA_CONF_FILE:[^=]*=(.*)$' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($cacheLine -and ($cacheLine.Matches[0].Groups[1].Value.Trim() -eq $extraConfStr)) {
            $canFastIncremental = $true
        }
    }

    if ($canFastIncremental) {
        Write-Info "Fast incremental build (reusing CMake cache; Ninja auto-reconfigures on conf/dts/git changes)"
        $westArgs = @("west", "build", "-d", $profileBuildDir)
    } else {
        $westArgs = @("west", "build", "-b", "nice_nano_v2", "--no-sysbuild", "-d", $profileBuildDir, $RepoRoot)
        if ($Pristine) { $westArgs += @("-p", "always") }
        $westArgs += @("--", ("-DEXTRA_CONF_FILE=" + $extraConfStr))
    }

    Push-Location $ncsWorkspace
    $prevPyUtf8 = $env:PYTHONUTF8
    $prevPyIo   = $env:PYTHONIOENCODING
    try {
        # Prevent Zephyr list_boards.py UnicodeDecodeError under Chinese Windows GBK locale
        $env:PYTHONUTF8 = "1"
        $env:PYTHONIOENCODING = "utf-8"
        & $NrfUtil sdk-manager toolchain launch --ncs-version $NcsVersion --install-dir $NcsDir -- @westArgs
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally {
        $env:PYTHONUTF8 = $prevPyUtf8
        $env:PYTHONIOENCODING = $prevPyIo
        Pop-Location
    }

    $srcUf2 = Join-Path $profileBuildDir "zephyr\zephyr.uf2"
    $dstDir = Split-Path -Parent $Uf2Path
    New-Item -ItemType Directory -Force -Path $dstDir | Out-Null
    Copy-Item -LiteralPath $srcUf2 -Destination $Uf2Path -Force
    Write-Info "Synced active UF2 -> build\zephyr\zephyr.uf2 (from build_$buildTag)"
    $null = Invoke-Verify
}

function Get-ArchivedReleases {
    if (-not (Test-Path $ReleasesDir)) { return @() }
    $list = @()
    foreach ($dir in (Get-ChildItem -Path $ReleasesDir -Directory | Sort-Object Name -Descending)) {
        $mf = Join-Path $dir.FullName "manifest.json"
        if (Test-Path $mf) {
            try {
                $m = Get-Content $mf -Raw -Encoding UTF8 | ConvertFrom-Json
                $uf2Full = Join-Path $dir.FullName $m.uf2_file
                if (Test-Path $uf2Full) {
                    $list += [PSCustomObject]@{
                        Tag        = $m.tag
                        Version    = $m.version
                        GitSha     = $m.git_sha
                        Branch     = $m.git_branch
                        CreatedAt  = $m.created_at
                        SlotPct    = $m.slot_pct
                        Sha256     = $m.sha256
                        Uf2Path    = $uf2Full
                        Dir        = $dir.FullName
                    }
                }
            } catch {}
        }
    }
    return @($list | Sort-Object CreatedAt -Descending)
}

function Resolve-ReleaseUf2([string]$WantedVersion) {
    $rels = @(Get-ArchivedReleases)
    if ($rels.Count -eq 0) {
        Write-Err "No archived releases found in $ReleasesDir. Run '.\tools\dev.ps1 release' on main first."
        exit 1
    }
    $sel = $null
    if (-not $WantedVersion -or $WantedVersion -eq "latest") {
        $sel = $rels[0]
    } else {
        $norm = $WantedVersion.TrimStart('v', 'V')
        $sel = $rels | Where-Object { $_.Version -eq $norm -or $_.Tag -eq "v$norm" } | Select-Object -First 1
        if (-not $sel) {
            Write-Err "Release '$WantedVersion' not found in $ReleasesDir. Run '.\tools\dev.ps1 releases' to list available releases."
            exit 1
        }
    }
    $actualHash = Get-FileSha256 $sel.Uf2Path
    if ($sel.Sha256 -and ($actualHash -ne $sel.Sha256.ToUpperInvariant())) {
        Write-Err "SHA256 mismatch for archived release $($sel.Tag)! Expected $($sel.Sha256), got $actualHash"
        exit 1
    }
    return $sel
}

function Invoke-Releases {
    $rels = @(Get-ArchivedReleases)
    if ($rels.Count -eq 0) {
        Write-Warn "No archived releases in $ReleasesDir yet. Run '.\tools\dev.ps1 release' on branch 'main'."
        return
    }
    Write-Info "Archived local releases ($ReleasesDir):"
    $rels | Select-Object Tag, GitSha, Branch, SlotPct, CreatedAt, @{Name="SHA256";Expression={$_.Sha256.Substring(0,12)}} | Format-Table -AutoSize
}

function Invoke-Release {
    $git = Get-GitInfo
    if (-not $git.Available) {
        Write-Err "Git repository not initialized."
        exit 1
    }
    if (-not $AllowDirty -and $git.Branch -ne "main") {
        Write-Err "Releases must be cut from 'main' branch (current: '$($git.Branch)'). Merge to main first or pass -AllowDirty."
        exit 1
    }
    if (-not $AllowDirty -and $git.Dirty) {
        Write-Err "Working tree has uncommitted changes. Commit or stash before cutting a release (or pass -AllowDirty)."
        exit 1
    }

    $ver = if ($Version) { $Version.TrimStart('v', 'V') } else { Get-RepoVersion }
    if ($ver -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z\.]+)?$') {
        Write-Err "Invalid semantic version '$ver' (expected e.g. 3.4.2)."
        exit 1
    }
    $tag = "v$ver"
    $curFileVer = Get-RepoVersion
    if ($curFileVer -ne $ver) {
        Write-Err "VERSION file is '$curFileVer' but requested release is '$ver'. Update VERSION and commit first."
        exit 1
    }

    Write-Info "Cutting release $tag (git=$($git.Sha), branch=$($git.Branch))..."
    Ensure-Venv
    Write-Info "Step 1/3: Running offline protocol & UF2 unit tests..."
    $env:PYTHONUTF8 = "1"
    $env:PYTHONIOENCODING = "utf-8"
    & $VenvPytest -v --basetemp (Join-Path $RepoRoot ".pytest_cache\tmp") (Join-Path $ToolsDir "test_protocols.py")
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Info "Step 2/3: Building & verifying firmware..."
    Invoke-Build -ForceReconfigure
    $vinfo = Invoke-Verify $Uf2Path

    Write-Info "Step 3/3: Archiving verified UF2 to releases\$tag ..."
    $relDir = Join-Path $ReleasesDir $tag
    New-Item -ItemType Directory -Force -Path $relDir | Out-Null
    $dirtySuffix = if ($git.Dirty) { "-dirty" } else { "" }
    $uf2Name = "pf550_z-${tag}-$($git.Sha)${dirtySuffix}.uf2"
    $dstUf2  = Join-Path $relDir $uf2Name
    Copy-Item -Path $Uf2Path -Destination $dstUf2 -Force
    $sha256 = Get-FileSha256 $dstUf2

    $manifest = [ordered]@{
        tag        = $tag
        version    = $ver
        git_sha    = "$($git.Sha)${dirtySuffix}"
        git_branch = $git.Branch
        created_at = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
        uf2_file   = $uf2Name
        sha256     = $sha256
        base_addr  = $vinfo.Base
        end_addr   = $vinfo.End
        payload_b  = $vinfo.Payload
        slot_pct   = $vinfo.SlotPct
    }
    $manifest | ConvertTo-Json -Depth 4 | Set-Content -Path (Join-Path $relDir "manifest.json") -Encoding UTF8

    if (-not $NoTag -and -not $git.Dirty) {
        $existingTag = ((& git -C $RepoRoot tag -l $tag 2>$null) -join "").Trim()
        if (-not $existingTag) {
            & git -C $RepoRoot tag -a $tag -m "PF550_Z release $tag ($($git.Sha))"
            if ($LASTEXITCODE -eq 0) {
                Write-Ok "Created annotated git tag: $tag"
            }
        } else {
            Write-Info "Git tag $tag already exists (kept existing tag)."
        }
    }

    Write-Ok "Release $tag archived: $dstUf2"
    Write-Ok "SHA256: $sha256"
    Write-Info "Flash daily PROD board safely with: .\tools\dev.ps1 flash -Target prod -Version $tag"
}

function Invoke-Board {
    $reg = Load-BoardRegistry
    Write-Info "Registered Dual-Board Inventory ($RegistryFile):"
    foreach ($role in @("dev", "prod")) {
        $b = $reg.boards.$role
        $ser = if ($b.serial) { $b.serial } else { "(未登记 / UNREGISTERED)" }
        Write-Host ("  [{0,-4}] {1} | Serial: {2} | Bootloader: {3}" -f $role.ToUpperInvariant(), $b.label, $ser, $b.bootloader)
    }

    $detectedSerial = ""
    $detectedMode   = ""
    $fwLine         = ""

    $uf2Serials = @(Get-ConnectedUf2Serials)
    if ($uf2Serials.Count -gt 1) {
        Write-Warn "Multiple UF2 boards connected simultaneously: $($uf2Serials -join ', '). Connect one board at a time."
    } elseif ($uf2Serials.Count -eq 1) {
        $detectedSerial = $uf2Serials[0]
        $detectedMode   = "UF2 Bootloader"
    }

    if (-not $detectedSerial) {
        Write-Info "No UF2 drive detected; probing Zephyr USB serial (pf ver)..."
        $rt = Get-RuntimeBoardInfo
        if ($rt.Connected) {
            $detectedSerial = $rt.Serial
            $detectedMode   = "Zephyr Runtime (pf ver)"
            $fwLine         = $rt.FwLine
        }
    }

    if (-not $detectedSerial) {
        Write-Warn "No nRF52840 board detected via UF2 or Zephyr serial."
        if ($Register) {
            Write-Err "Cannot register '$Register' without a connected board."
            exit 1
        }
        return
    }

    $roleEntry = Resolve-BoardRole $detectedSerial
    $roleText  = if ($roleEntry) { "$($roleEntry.role.ToUpperInvariant()) - $($roleEntry.label)" } else { "UNREGISTERED" }
    Write-Ok "Connected board: Serial=$detectedSerial | Mode=$detectedMode | Role=$roleText"
    if ($fwLine) { Write-Host "      $fwLine" -ForegroundColor DarkGray }

    if ($Register) {
        $otherRole = if ($Register -eq "dev") { "prod" } else { "dev" }
        if ($reg.boards.$otherRole.serial -and ($reg.boards.$otherRole.serial.ToUpperInvariant() -eq $detectedSerial)) {
            Write-Err "Serial $detectedSerial is already registered as '$otherRole'! Refusing duplicate binding."
            exit 1
        }
        $reg.boards.$Register.serial = $detectedSerial
        $reg | ConvertTo-Json -Depth 5 | Set-Content -Path $RegistryFile -Encoding UTF8
        Write-Ok "Registered Serial $detectedSerial as [$($Register.ToUpperInvariant())] in $RegistryFile"
    }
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
    $git = Get-GitInfo
    $selectedUf2  = $Uf2Path
    $isReleaseImg = $false
    $verLabel     = "v$(Get-RepoVersion) ($($git.Branch)/$($git.Sha)$(if($git.Dirty){'-dirty'}))"

    if ($Version) {
        $rel = Resolve-ReleaseUf2 $Version
        $selectedUf2  = $rel.Uf2Path
        $isReleaseImg = $true
        $verLabel     = "$($rel.Tag) ($($rel.GitSha))"
        Write-Info "Selected archived release: $verLabel -> $selectedUf2"
    } elseif ($Target -eq "prod" -and -not $Force) {
        $rel = Resolve-ReleaseUf2 "latest"
        $selectedUf2  = $rel.Uf2Path
        $isReleaseImg = $true
        $verLabel     = "$($rel.Tag) ($($rel.GitSha))"
        Write-Info "PROD target selected -> automatically using latest verified release: $verLabel"
    } else {
        Write-Info "Selected workspace build: $verLabel -> $selectedUf2"
    }

    $null = Invoke-Verify $selectedUf2
    $uf2Sha256 = Get-FileSha256 $selectedUf2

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

    # --- Dual-Board Serial Identification & PROD Safety Guard ---
    $uf2Serials = @(Get-ConnectedUf2Serials)
    $boardSerial = if ($uf2Serials.Count -eq 1) { $uf2Serials[0] } else { "" }
    $roleEntry   = Resolve-BoardRole $boardSerial
    $boardRole   = if ($roleEntry) { $roleEntry.role } else { "unregistered" }

    if ($roleEntry) {
        Write-Info ("Identified board: [{0}] {1} (Serial={2})" -f $boardRole.ToUpperInvariant(), $roleEntry.label, $boardSerial)
    } elseif ($boardSerial) {
        Write-Warn "Connected board Serial=$boardSerial is NOT registered in boards\boards.json (run '.\tools\dev.ps1 board -Register prod|dev')."
    }

    if ($Target -ne "auto" -and $roleEntry -and ($roleEntry.role -ne $Target) -and -not $Force) {
        Write-Err ("TARGET MISMATCH! Requested -Target {0}, but connected board is [{1}] ({2}). Aborting! (Pass -Force to override)" -f $Target, $boardRole.ToUpperInvariant(), $boardSerial)
        exit 1
    }

    if ($boardRole -eq "prod" -and -not $isReleaseImg -and -not $Force) {
        Write-Err "PROD BOARD GUARD: Refusing to flash unarchived dev build onto daily PROD board ($boardSerial)!"
        Write-Warn "Use '.\tools\dev.ps1 flash -Target prod' (latest stable release) or '.\tools\dev.ps1 flash -Target prod -Version vX.Y.Z', or pass -Force."
        exit 1
    }

    $dst = Join-Path $found.Root "zephyr.uf2"
    Write-Info "Copying $selectedUf2 -> $dst ..."
    Copy-Item -Path $selectedUf2 -Destination $dst -Force
    $srcKind = if ($isReleaseImg) { "release" } else { "build" }
    Record-FlashHistory -Serial $boardSerial -Role $boardRole -SourceKind $srcKind -VerLabel $verLabel -Sha256 $uf2Sha256
    Write-Ok "UF2 copied ($verLabel -> $boardRole $boardSerial)! Waiting for board to reboot..."
    Start-Sleep -Seconds 2

    if (-not $NoMonitor) {
        Invoke-Monitor
    }
}

function Invoke-Monitor {
    Ensure-Venv
    $pyArgs = @(Join-Path $ToolsDir "serial_monitor.py")
    if ($Port)          { $pyArgs += @("--port", $Port) }
    if ($Filter)        { $pyArgs += @("--filter", $Filter) }
    if ($Cmd)           { $pyArgs += @("--cmd", $Cmd) }
    if ($Duration -gt 0){ $pyArgs += @("--duration", "$Duration") }
    if ($NoLog)         { $pyArgs += @("--no-log") }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-Studio([string]$DefaultTab = "lab") {
    Ensure-Venv
    $html = Join-Path $ToolsDir "pf550_studio.html"
    if (-not (Test-Path $html)) {
        Write-Err "PF550_Z Studio not found at $html"
        exit 1
    }
    $url = "http://127.0.0.1:$LabPort/pf550_studio.html#$DefaultTab"
    Write-Info "Serving PF550_Z Studio at $url (Press Ctrl+C to stop)"
    if (-not $NoBrowser) {
        Start-Process $url
    }
    & $VenvPython -m http.server $LabPort --bind 127.0.0.1 --directory $ToolsDir
    exit $LASTEXITCODE
}

function Invoke-Lab {
    Invoke-Studio -DefaultTab "lab"
}

function Invoke-Coach {
    Invoke-Studio -DefaultTab "coach"
}

function Invoke-SyncCoach {
    Ensure-Venv
    $srcDir = Join-Path $ToolsDir "coach_reports"
    $destDir = if ($OutDir) { $OutDir } else { "G:\我的云端硬盘\中转\划船机\coach_reports" }
    Write-Info "Rebuilding index and mirroring coach reports: $srcDir -> $destDir"
    & $VenvPython (Join-Path $ToolsDir "rowing_analyzer.py") index --dir $srcDir --mirror-dir $destDir
    $rc = $LASTEXITCODE
    if ($rc -eq 0) {
        try {
            & $VenvPython (Join-Path $ToolsDir "agy_queue.py") sync --quiet | Out-Host
        } catch {}
    }
    exit $rc
}

function Invoke-DailySync {
    Ensure-Venv
    $driveRoot = "G:\我的云端硬盘\中转\划船机"
    $reportsDir = Join-Path $ToolsDir "coach_reports"
    $apiSrc = if ($Source -eq "all") { "auto" } else { $Source }
    $srcRaw = if ($OutDir) { $OutDir } elseif (Test-Path -LiteralPath $driveRoot) { $driveRoot } else { Join-Path $LogsDir "pulled" }
    $fails = 0

    Write-Info "[1/4] Refreshing Intervals.icu + Garmin wellness ($Days days)..."
    & $VenvPython (Join-Path $ToolsDir "sync_wellness.py") --days "$Days" --source $Source
    if ($LASTEXITCODE -ne 0) { Write-Warn "Stage 1 (wellness) exited with code $LASTEXITCODE"; $fails++ }

    Write-Info "[2/4] Batch-extracting missing raw rowing logs from $srcRaw..."
    & $VenvPython (Join-Path $ToolsDir "rowing_analyzer.py") batch-extract --src-dir $srcRaw --out-dir $reportsDir --only-missing
    if ($LASTEXITCODE -ne 0) { Write-Warn "Stage 2 (sync-raw) exited with code $LASTEXITCODE"; $fails++ }

    Write-Info "[3/4] Batch-syncing missing multi-sport workouts ($Days days)..."
    & $VenvPython (Join-Path $ToolsDir "multisport_analyzer.py") sync-recent --sport all --days "$Days" --source $apiSrc
    if ($LASTEXITCODE -ne 0) { Write-Warn "Stage 3 (sport-sync) exited with code $LASTEXITCODE"; $fails++ }

    Write-Info "[4/4] Rebuilding index, mirroring to Drive, and reconciling agy_queue..."
    $idxArgs = @((Join-Path $ToolsDir "rowing_analyzer.py"), "index", "--dir", $reportsDir)
    if (-not $NoSync -and (Test-Path -LiteralPath $driveRoot)) {
        $idxArgs += @("--mirror-dir", (Join-Path $driveRoot "coach_reports"))
    }
    & $VenvPython @idxArgs
    if ($LASTEXITCODE -ne 0) { Write-Warn "Stage 4 (index/mirror) exited with code $LASTEXITCODE"; $fails++ }
    if (-not $NoSync -and (Test-Path -LiteralPath $driveRoot)) {
        & $VenvPython (Join-Path $ToolsDir "agy_queue.py") sync --quiet | Out-Host
        & $VenvPython (Join-Path $ToolsDir "agy_queue.py") list | Out-Host
    }

    if ($fails -gt 0) {
        Write-Warn "daily-sync finished with $fails stage warning(s)/error(s)."
        exit 1
    }
    Write-Ok "daily-sync completed cleanly (4/4 stages OK)."
    exit 0
}

function Invoke-SyncRaw {
    Ensure-Venv
    $driveRoot = "G:\我的云端硬盘\中转\划船机"
    $srcDir = if ($OutDir) { $OutDir } elseif (Test-Path -LiteralPath $driveRoot) { $driveRoot } else { Join-Path $LogsDir "pulled" }
    $outDir = Join-Path $ToolsDir "coach_reports"
    $pyArgs = @(
        (Join-Path $ToolsDir "rowing_analyzer.py"),
        "batch-extract",
        "--src-dir", $srcDir,
        "--out-dir", $outDir
    )
    if ($Force) { $pyArgs += "--force" } else { $pyArgs += "--only-missing" }
    $mirrorDir = Join-Path $driveRoot "coach_reports"
    if (-not $NoSync -and (Test-Path -LiteralPath $driveRoot)) {
        $pyArgs += @("--mirror-dir", $mirrorDir)
    }
    Write-Info "Batch-extracting raw rowing logs: $srcDir -> $outDir"
    & $VenvPython @pyArgs
    $rc = $LASTEXITCODE
    if ($rc -eq 0 -and -not $NoSync) {
        try {
            & $VenvPython (Join-Path $ToolsDir "agy_queue.py") sync --quiet | Out-Host
        } catch {}
    }
    exit $rc
}

function Invoke-Doctor {
    Ensure-Venv
    $pyArgs = @(Join-Path $ToolsDir "doctor.py")
    if ($OutDir) { $pyArgs += @("--drive-root", $OutDir) }
    if ($Strict) { $pyArgs += "--strict" }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-AgyQueue {
    Ensure-Venv
    $pyArgs = @(Join-Path $ToolsDir "agy_queue.py")
    if ($OutDir) { $pyArgs += @("--root-dir", $OutDir) }
    $pyArgs += $QueueAction
    if ($QueueAction -eq "extract") {
        if ($QueueFile) { $pyArgs += @("--file", $QueueFile) }
        elseif ($ReportId) { $pyArgs += @("--session-id", $ReportId) }
        if ($Copy) { $pyArgs += @("--copy") }
    } elseif ($QueueAction -eq "done") {
        if ($QueueFile) { $pyArgs += @("--file", $QueueFile) }
        elseif ($ReportId) { $pyArgs += @("--session-id", $ReportId) }
        if ($Reset) { $pyArgs += @("--reset") }
    }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-Pull {
    Ensure-Venv
    $pyArgs = @(Join-Path $ToolsDir "pull_board.py")
    if ($Ble)             { $pyArgs += @("--ble") }
    if ($Events -gt 0)    { $pyArgs += @("--events", "$Events") }
    if ($AutoHold)        { $pyArgs += @("--auto-hold") }
    if ($Sys)             { $pyArgs += @("--sys") }
    if ($Flush)           { $pyArgs += @("--flush") }
    if ($Cfg)             { $pyArgs += @("--cfg") }
    if ($CfgSet)          { $pyArgs += @("--cfg-set", $CfgSet) }
    if ($CfgReset)        { $pyArgs += @("--cfg-reset") }
    if ($ScanPattern)     { $pyArgs += @("--scan", $ScanPattern) }
    if ($NoPull)          { $pyArgs += @("--no-pull") }
    if ($ClearTarget)     { $pyArgs += @("--clear", $ClearTarget) }
    if ($Port)            { $pyArgs += @("--port", $Port) }
    if ($SessionId -gt 0) { $pyArgs += @("--session", "$SessionId") }
    if ($OutDir)          { $pyArgs += @("--out-dir", $OutDir) }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-Wellness {
    Ensure-Venv
    $pyArgs = @((Join-Path $ToolsDir "sync_wellness.py"), "--days", "$Days", "--source", $Source)
    if ($Status) { $pyArgs += "--status" }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-WellnessInit {
    Ensure-Venv
    $pyArgs = @(
        (Join-Path $ToolsDir "init_wellness_history.py"),
        "--years", "$Years",
        "--garmin-wellness-days", "$GarminWellnessDays",
        "--source", $Source
    )
    if ($Summary) { $pyArgs += "--summary" }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-SportList {
    Ensure-Venv
    $apiSrc = if ($Source -eq "all") { "auto" } else { $Source }
    $sp = if ($Sport -eq "auto") { "all" } else { $Sport }
    $pyArgs = @(
        (Join-Path $ToolsDir "multisport_analyzer.py"),
        "list",
        "--sport", $sp,
        "--days", "$Days",
        "--source", $apiSrc
    )
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-SportExtract {
    Ensure-Venv
    $apiSrc = if ($Source -eq "all") { "auto" } else { $Source }
    $sp = if ($Sport -eq "all") { "auto" } else { $Sport }
    $pyArgs = @(
        (Join-Path $ToolsDir "multisport_analyzer.py"),
        "extract",
        "--sport", $sp,
        "--source", $apiSrc,
        "--days", "$Days",
        "--rebuild-index"
    )
    if ($FitFile)    { $pyArgs += @("--fit", $FitFile) }
    elseif ($ActivityId) { $pyArgs += @("--activity-id", $ActivityId) }
    else             { $pyArgs += @("--latest") }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-SportSync {
    Ensure-Venv
    $apiSrc = if ($Source -eq "all") { "auto" } else { $Source }
    $sp = if ($Sport -eq "auto" -or $Sport -eq "rowing") { "all" } else { $Sport }
    $driveRoot = "G:\我的云端硬盘\中转\划船机"
    $pyArgs = @(
        (Join-Path $ToolsDir "multisport_analyzer.py"),
        "sync-recent",
        "--sport", $sp,
        "--days", "$Days",
        "--source", $apiSrc
    )
    if ($Force) { $pyArgs += "--force" }
    if (-not $NoSync -and (Test-Path -LiteralPath $driveRoot)) {
        $pyArgs += @("--mirror-dir", (Join-Path $driveRoot "coach_reports"))
    }
    Write-Info "Batch-syncing recent multi-sport workouts (sport=$sp, days=$Days, source=$apiSrc)..."
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-SportOverall {
    Ensure-Venv
    $pyArgs = @(
        (Join-Path $ToolsDir "multisport_analyzer.py"),
        "extract-overall",
        "--days", "$Days",
        "--rebuild-index"
    )
    & $VenvPython @pyArgs
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if ($Copy) {
        $briefArgs = @(
            (Join-Path $ToolsDir "coach_brief.py"),
            "--sport", "overall",
            "--latest",
            "--copy"
        )
        if ($Pretty) { $briefArgs += @("--pretty") }
        & $VenvPython @briefArgs
        exit $LASTEXITCODE
    }
    exit 0
}

function Invoke-AiBrief {
    Ensure-Venv
    $pyArgs = @(
        (Join-Path $ToolsDir "coach_brief.py"),
        "--sport", $Sport
    )
    if ($ReportFile) { $pyArgs += @("--report", $ReportFile) }
    elseif ($ReportId) { $pyArgs += @("--session-id", $ReportId) }
    else { $pyArgs += @("--latest") }
    if ($OutDir) { $pyArgs += @("--out", $OutDir) }
    if ($Pretty) { $pyArgs += @("--pretty") }
    if ($Copy) { $pyArgs += @("--copy") }
    & $VenvPython @pyArgs
    exit $LASTEXITCODE
}

function Invoke-AiMerge {
    Ensure-Venv
    $reportsDir = Join-Path $ToolsDir "coach_reports"
    $targetReport = ""
    if ($ReportFile) {
        $targetReport = $ReportFile
    } elseif ($ReportId) {
        $rid = $ReportId.Trim()
        if ($rid -like "report_*.json") {
            $targetReport = Join-Path $reportsDir $rid
        } else {
            $targetReport = Join-Path $reportsDir "report_${rid}.json"
        }
    } else {
        $candidates = Get-ChildItem -Path $reportsDir -Filter "report_*.json" -File | Sort-Object LastWriteTime -Descending
        foreach ($cand in $candidates) {
            if ($Sport -eq "all") {
                $targetReport = $cand.FullName
                break
            }
            try {
                $meta = Get-Content -LiteralPath $cand.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
                $sp = if ($meta.sport) { [string]$meta.sport } else { "rowing" }
                if ($sp -eq $Sport) {
                    $targetReport = $cand.FullName
                    break
                }
            } catch {}
        }
    }
    if (-not $targetReport -or -not (Test-Path -LiteralPath $targetReport)) {
        Write-Err "Target report not found (sport=$Sport, reportId=$ReportId, reportFile=$ReportFile)."
        exit 1
    }

    $aiPath = ""
    if ($AiFile) {
        $aiPath = $AiFile
        if (-not (Test-Path -LiteralPath $aiPath)) {
            Write-Err "AI JSON file not found: $aiPath"
            exit 1
        }
    } else {
        $clip = Get-Clipboard -Raw
        if (-not $clip -or -not $clip.Trim()) {
            Write-Err "Clipboard is empty. Copy the AI JSON response first, or pass -AiFile <path>."
            exit 1
        }
        New-Item -ItemType Directory -Force -Path $LogsDir | Out-Null
        $aiPath = Join-Path $LogsDir "ai_coach_clipboard.json"
        [System.IO.File]::WriteAllText($aiPath, $clip, [System.Text.UTF8Encoding]::new($false))
    }

    Write-Info "Merging AI review into $(Split-Path -Leaf $targetReport)..."
    & $VenvPython (Join-Path $ToolsDir "rowing_analyzer.py") "merge-ai" "--report" $targetReport "--ai" $aiPath
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if (-not $NoSync) {
        Invoke-SyncCoach
    }
    exit 0
}

function Invoke-ReviewPrep {
    Ensure-Venv
    $driveRoot = "G:\我的云端硬盘\中转\划船机"
    $driveWellness = Join-Path $driveRoot "wellness"
    $reportsDir = Join-Path $ToolsDir "coach_reports"

    # 1) Mirror fresher wellness snapshots from Drive into local logs/ if available
    if (Test-Path -LiteralPath $driveWellness) {
        New-Item -ItemType Directory -Force -Path $LogsDir | Out-Null
        foreach ($wf in @("wellness_context.json", "wellness_baseline.json")) {
            $srcW = Join-Path $driveWellness $wf
            $dstW = Join-Path $LogsDir $wf
            if (Test-Path -LiteralPath $srcW) {
                $needCopy = (-not (Test-Path -LiteralPath $dstW)) -or ((Get-Item -LiteralPath $srcW).LastWriteTimeUtc -gt (Get-Item -LiteralPath $dstW).LastWriteTimeUtc)
                if ($needCopy) {
                    Copy-Item -LiteralPath $srcW -Destination $dstW -Force
                    Write-Info "Synced fresher $wf from Google Drive -> logs\"
                }
            }
        }
    }

    # 2) Resolve target raw export (explicit -RawFile or newest pf550_*.json in Drive/logs/pulled)
    $rawPath = ""
    if ($RawFile) {
        $rawPath = $RawFile
        if (-not (Test-Path -LiteralPath $rawPath)) {
            Write-Err "Raw export file not found: $rawPath"
            exit 1
        }
    } else {
        $searchDir = if ($OutDir) { $OutDir } elseif (Test-Path -LiteralPath $driveRoot) { $driveRoot } else { Join-Path $LogsDir "pulled" }
        if (-not (Test-Path -LiteralPath $searchDir)) {
            Write-Err "Raw export directory not found: $searchDir"
            exit 1
        }
        $latestRaw = Get-ChildItem -LiteralPath $searchDir -File |
            Where-Object { $_.Name -match '^pf550_(ble|curves|board)_.*\.json$' } |
            Sort-Object LastWriteTime -Descending |
            Select-Object -First 1
        if (-not $latestRaw) {
            Write-Err "No pf550_(ble|curves|board)_*.json found in $searchDir"
            exit 1
        }
        $rawPath = $latestRaw.FullName
    }

    Write-Info "Preparing rowing review from: $rawPath"
    $pyArgs = @(
        (Join-Path $ToolsDir "rowing_analyzer.py"),
        "extract",
        "--json", $rawPath,
        "--out-dir", $reportsDir
    )
    if ($LogFile) {
        if (-not (Test-Path -LiteralPath $LogFile)) {
            Write-Err "Serial log file not found: $LogFile"
            exit 1
        }
        $pyArgs += @("--log", $LogFile)
    }

    & $VenvPython @pyArgs
    $rc = $LASTEXITCODE
    if ($rc -ne 0) { exit $rc }

    if ($Copy) {
        & $VenvPython (Join-Path $ToolsDir "coach_brief.py") --sport rowing --latest --copy
        exit $LASTEXITCODE
    }
    exit 0
}

function Invoke-ReviewFinish {
    Invoke-AiMerge
}

function Write-Utf8NoBom([string]$Path, [string]$Content) {
    $parent = Split-Path -Parent $Path
    if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
    [System.IO.File]::WriteAllText($Path, $Content, [System.Text.UTF8Encoding]::new($false))
}

function Get-GasConfigPath {
    return (Join-Path $ToolsDir ".clasp\config.json")
}

function Read-GasConfig {
    $cfg = @{
        coach  = @{ scriptId = ""; deploymentId = "" }
        upload = @{ scriptId = ""; deploymentId = "" }
    }
    $cfgPath = Get-GasConfigPath
    if (Test-Path $cfgPath) {
        try {
            $raw = Get-Content $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
            foreach ($k in @("coach", "upload")) {
                if ($raw.PSObject.Properties.Name -contains $k -and $raw.$k) {
                    if ($raw.$k.PSObject.Properties.Name -contains "scriptId" -and $raw.$k.scriptId) {
                        $cfg[$k].scriptId = [string]$raw.$k.scriptId
                    }
                    if ($raw.$k.PSObject.Properties.Name -contains "deploymentId" -and $raw.$k.deploymentId) {
                        $cfg[$k].deploymentId = [string]$raw.$k.deploymentId
                    }
                }
            }
        } catch {
            Write-Warn "Failed to parse $cfgPath; starting from empty config."
        }
    }
    return $cfg
}

function Save-GasConfig($Cfg) {
    $cfgPath = Get-GasConfigPath
    $json = $Cfg | ConvertTo-Json -Depth 6
    Write-Utf8NoBom -Path $cfgPath -Content ($json + "`n")
}

function Assert-ClaspAvailable {
    $cmd = Get-Command clasp -ErrorAction SilentlyContinue
    if (-not $cmd) {
        Write-Err "clasp is not installed or not on PATH. Install with: npm install -g @google/clasp"
        exit 1
    }
    return $cmd.Source
}

function Get-ClaspVersion {
    $out = (& clasp --version 2>&1 | Out-String).Trim()
    return $out
}

function Get-GasStageDir([string]$TargetName) {
    return (Join-Path $ToolsDir ".clasp\$TargetName")
}

function Sync-GasStage([string]$TargetName, [string]$BoundScriptId, [switch]$ResetManifest) {
    $stageDir = Get-GasStageDir $TargetName
    New-Item -ItemType Directory -Force -Path $stageDir | Out-Null

    if ($TargetName -eq "coach") {
        Copy-Item -LiteralPath (Join-Path $ToolsDir "gas_wellness_sync.gs") -Destination (Join-Path $stageDir "Code.gs") -Force
        Copy-Item -LiteralPath (Join-Path $ToolsDir "gas_coach_ui.html") -Destination (Join-Path $stageDir "CoachUI.html") -Force
        $access = "MYSELF"
    } else {
        Copy-Item -LiteralPath (Join-Path $ToolsDir "gas_log_upload.gs") -Destination (Join-Path $stageDir "Code.gs") -Force
        $access = "ANYONE_ANONYMOUS"
    }

    $manifestPath = Join-Path $stageDir "appsscript.json"
    if ($ResetManifest -or -not (Test-Path $manifestPath)) {
        $manifest = @{
            timeZone         = "Asia/Shanghai"
            dependencies     = @{}
            exceptionLogging = "STACKDRIVER"
            runtimeVersion   = "V8"
            webapp           = @{
                executeAs = "USER_DEPLOYING"
                access    = $access
            }
        }
        Write-Utf8NoBom -Path $manifestPath -Content (($manifest | ConvertTo-Json -Depth 6) + "`n")
        Write-Info "Wrote default appsscript.json ($access) -> $manifestPath"
    }

    if ($BoundScriptId) {
        $claspJsonPath = Join-Path $stageDir ".clasp.json"
        $claspObj = [ordered]@{
            scriptId = $BoundScriptId
            rootDir  = "."
        }
        Write-Utf8NoBom -Path $claspJsonPath -Content (($claspObj | ConvertTo-Json -Depth 4) + "`n")
    }

    return $stageDir
}

function Invoke-GasPushStage([string]$TargetName, [string]$BoundScriptId) {
    $stageDir = Sync-GasStage -TargetName $TargetName -BoundScriptId $BoundScriptId -ResetManifest:$Force
    Write-Info "Pushing GAS target '$TargetName' from $stageDir ..."
    Push-Location $stageDir
    try {
        & clasp push --force | Out-Host
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally {
        Pop-Location
    }
    Write-Ok "Pushed GAS target '$TargetName' ($BoundScriptId)."
}

function Invoke-Gas {
    $null = Assert-ClaspAvailable
    $cfg = Read-GasConfig
    $rcPath = Join-Path $HOME ".clasprc.json"
    $loggedIn = Test-Path $rcPath
    $prevOutEnc = [Console]::OutputEncoding

    try {
        [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
        switch ($GasAction) {
        "status" {
            $ver = Get-ClaspVersion
            Write-Info "clasp version: $ver"
            if ($loggedIn) {
                Write-Ok "Auth file found: $rcPath"
            } else {
                Write-Warn "Not logged in ($rcPath missing). Enable Apps Script API at https://script.google.com/home/usersettings then run: .\tools\dev.ps1 gas -GasAction login"
            }
            Write-Info ("Config file: " + (Get-GasConfigPath))
            foreach ($t in @("coach", "upload")) {
                $sid = if ($cfg[$t].scriptId) { $cfg[$t].scriptId } else { "(unbound)" }
                $did = if ($cfg[$t].deploymentId) { $cfg[$t].deploymentId } else { "(unset)" }
                Write-Host ("  [{0}] scriptId={1}  deploymentId={2}" -f $t, $sid, $did)
            }
            exit 0
        }
        "login" {
            Write-Info "Before logging in, ensure 'Google Apps Script API' is ON at:"
            Write-Host "  https://script.google.com/home/usersettings" -ForegroundColor Yellow
            & clasp login
            exit $LASTEXITCODE
        }
        "bind" {
            $entry = $cfg[$GasTarget]
            $newSid = if ($ScriptId) { $ScriptId.Trim() } else { $entry.scriptId }
            if (-not $newSid) {
                Write-Err "Missing -ScriptId. Usage: .\tools\dev.ps1 gas -GasAction bind -GasTarget $GasTarget -ScriptId <YOUR_SCRIPT_ID> [-DeploymentId <YOUR_DEPLOYMENT_ID>]"
                exit 1
            }
            $entry.scriptId = $newSid
            if ($DeploymentId) {
                $entry.deploymentId = $DeploymentId.Trim()
            }
            $cfg[$GasTarget] = $entry
            Save-GasConfig $cfg
            $stageDir = Sync-GasStage -TargetName $GasTarget -BoundScriptId $newSid -ResetManifest:$Force
            Write-Ok "Bound GAS target '$GasTarget' -> scriptId=$newSid, deploymentId=$(if ($entry.deploymentId) { $entry.deploymentId } else { '(unset)' })"

            if ($loggedIn -and -not $DeploymentId) {
                Write-Info "Fetching existing deployments for '$GasTarget'..."
                Push-Location $stageDir
                try {
                    & clasp deployments
                } finally {
                    Pop-Location
                }
                Write-Info "To update an existing Web App URL in-place, run: .\tools\dev.ps1 gas -GasAction bind -GasTarget $GasTarget -DeploymentId <ID>"
            }
            exit 0
        }
        "push" {
            $sid = $cfg[$GasTarget].scriptId
            if (-not $sid) {
                Write-Err "GAS target '$GasTarget' is not bound yet. Run: .\tools\dev.ps1 gas -GasAction bind -GasTarget $GasTarget -ScriptId <YOUR_SCRIPT_ID>"
                exit 1
            }
            Invoke-GasPushStage -TargetName $GasTarget -BoundScriptId $sid
            exit 0
        }
        "deploy" {
            $sid = $cfg[$GasTarget].scriptId
            if (-not $sid) {
                Write-Err "GAS target '$GasTarget' is not bound yet. Run: .\tools\dev.ps1 gas -GasAction bind -GasTarget $GasTarget -ScriptId <YOUR_SCRIPT_ID>"
                exit 1
            }
            Invoke-GasPushStage -TargetName $GasTarget -BoundScriptId $sid
            $stageDir = Get-GasStageDir $GasTarget
            $desc = if ($Message) { $Message } else { "PF550_Z $GasTarget $(Get-Date -Format 'yyyy-MM-dd HH:mm')" }
            $depId = if ($DeploymentId) { $DeploymentId.Trim() } else { $cfg[$GasTarget].deploymentId }

            Push-Location $stageDir
            try {
                if ($depId) {
                    Write-Info "Updating existing deployment $depId ($desc)..."
                    & clasp deploy -i $depId -d $desc
                    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
                    Write-Ok "Updated GAS deployment '$GasTarget' in-place ($depId)."
                } else {
                    Write-Info "Creating new deployment ($desc)..."
                    $outLines = & clasp deploy -d $desc 2>&1
                    $code = $LASTEXITCODE
                    foreach ($line in $outLines) { Write-Host $line }
                    if ($code -ne 0) { exit $code }
                    $joined = ($outLines | Out-String)
                    if ($joined -match '(?:Deployed\s+|-\s+)(AKfyc[A-Za-z0-9_-]+)') {
                        $detectedId = $Matches[1]
                        $cfg[$GasTarget].deploymentId = $detectedId
                        Save-GasConfig $cfg
                        Write-Ok "Saved deploymentId=$detectedId for '$GasTarget' (future deploys will update in-place)."
                    } else {
                        Write-Warn "Could not auto-detect deploymentId. Run '.\tools\dev.ps1 gas -GasAction deployments -GasTarget $GasTarget' and bind it with -DeploymentId."
                    }
                }
            } finally {
                Pop-Location
            }
            exit 0
        }
        "deployments" {
            $sid = $cfg[$GasTarget].scriptId
            if (-not $sid) {
                Write-Err "GAS target '$GasTarget' is not bound yet. Run: .\tools\dev.ps1 gas -GasAction bind -GasTarget $GasTarget -ScriptId <YOUR_SCRIPT_ID>"
                exit 1
            }
            $stageDir = Sync-GasStage -TargetName $GasTarget -BoundScriptId $sid
            Push-Location $stageDir
            try {
                & clasp deployments
                exit $LASTEXITCODE
            } finally {
                Pop-Location
            }
        }
        "open" {
            $sid = $cfg[$GasTarget].scriptId
            if (-not $sid) {
                Write-Err "GAS target '$GasTarget' is not bound yet. Run: .\tools\dev.ps1 gas -GasAction bind -GasTarget $GasTarget -ScriptId <YOUR_SCRIPT_ID>"
                exit 1
            }
            $stageDir = Sync-GasStage -TargetName $GasTarget -BoundScriptId $sid
            $ver = Get-ClaspVersion
            $major = 2
            if ($ver -match '^(\d+)\.') { $major = [int]$Matches[1] }
            Push-Location $stageDir
            try {
                if ($major -ge 3) {
                    & clasp open-script
                } else {
                    & clasp open
                }
                exit $LASTEXITCODE
            } finally {
                Pop-Location
            }
        }
        }
    } finally {
        [Console]::OutputEncoding = $prevOutEnc
    }
}

function Invoke-TestBle {
    Ensure-Venv
    New-Item -ItemType Directory -Force -Path $LogsDir | Out-Null
    $stamp  = Get-Date -Format "yyyyMMdd_HHmmss"
    $report = Join-Path $LogsDir "ble_verify_${Mode}_${stamp}.json"
    Write-Info "Running PC BLE verifier (mode=$Mode, target=$BleTarget, seconds=$Seconds)..."
    & $VenvPython (Join-Path $ToolsDir "ble_verify.py") `
        --mode $Mode --target $BleTarget --seconds $Seconds --report $report
    exit $LASTEXITCODE
}

function Invoke-TestUnit {
    Ensure-Venv
    Write-Info "Running offline protocol & UF2 unit tests..."
    $env:PYTHONUTF8 = "1"
    $env:PYTHONIOENCODING = "utf-8"
    & $VenvPytest -v --basetemp (Join-Path $RepoRoot ".pytest_cache\tmp") (Join-Path $ToolsDir "test_protocols.py")
    exit $LASTEXITCODE
}

function Show-Help {
    Write-Host @"
PF550_Z Developer, Release & Dual-Board Toolchain (tools\dev.ps1)

Board & Version Management:
  .\tools\dev.ps1 board                          Show DEV/PROD registry & detect connected board
  .\tools\dev.ps1 board -Register prod           Register currently connected board as daily PROD board
  .\tools\dev.ps1 release                        (on main) test + build + archive releases/vX.Y.Z + git tag
  .\tools\dev.ps1 releases                       List all archived local releases for flash/rollback

Build, Verify & Flash:
  .\tools\dev.ps1 build [-LogProfile debug|coach] [-Sim] [-Pristine]
                                                 Build firmware (DEBUG=DEV board, COACH=128KB stroke blackbox)
  .\tools\dev.ps1 verify                         Verify build\zephyr\zephyr.uf2 (S340 base & familyId)
  .\tools\dev.ps1 flash                          Flash current build to DEV board (blocks PROD guard!)
  .\tools\dev.ps1 flash -Target prod             Flash latest archived stable release to daily PROD board
  .\tools\dev.ps1 flash -Target prod -Version v3.4.2
                                                 Flash or rollback PROD board to a specific archived release

Debug & Testing:
  .\tools\dev.ps1 monitor [-Port COM14] [-Cmd "pf ver"] [-Duration 10]
  .\tools\dev.ps1 studio [-LabPort 8765]         Open unified PF550_Z Studio Web App (Lab + Device Sync + AI Coach)
  .\tools\dev.ps1 lab / coach                    Open PF550_Z Studio directly on #lab or #coach tab
  .\tools\dev.ps1 sync-coach [-OutDir <path>]    Mirror local coach_reports/ -> Google Drive coach_reports/ for Private GAS Coach
  .\tools\dev.ps1 sync-raw [-OutDir <src>] [-Force] [-NoSync]
                                                 Batch-extract missing raw pf550_*.json exports into coach_reports/ & briefs
  .\tools\dev.ps1 daily-sync [-Days 14] [-Source all|intervals|garmin] [-NoSync]
                                                 One-click 4-stage catch-up: wellness -> sync-raw -> sport-sync -> mirror/queue
  .\tools\dev.ps1 pull [-Ble] [-Events 50] [-AutoHold] [-SessionId N] [-Sys] [-Flush] [-Cfg] [-CfgSet "k v"] [-CfgReset] [-ScanPattern "PF-R550*"] [-NoPull]
                                                 Pull COACH/DEBUG sessions or run wireless ops over USB / BLE (PF550-Sync)
  .\tools\dev.ps1 wellness [-Days 14] [-Source all|intervals|garmin] [-Status]
                                                 Sync Intervals.icu & Garmin recovery/cross-sport context (-Status prints offline)
  .\tools\dev.ps1 wellness-init [-Years 5] [-GarminWellnessDays 90] [-Source all|intervals|garmin] [-Summary]
                                                 One-time multi-year backfill (-Summary prints cached baseline offline)
  .\tools\dev.ps1 sport-list [-Sport all|cycling|running|swimming|rowing|other] [-Days 30]
                                                 List recent multi-sport workouts from Intervals.icu / Garmin
  .\tools\dev.ps1 sport-extract -Sport cycling|running|swimming|other [-ActivityId i123 | -FitFile x.fit | -Latest]
                                                 Extract deterministic Cycling/Running/Swimming/Other report into coach_reports/
  .\tools\dev.ps1 sport-sync [-Sport all|cycling|running|swimming|other] [-Days 14] [-Force] [-NoSync]
                                                 Batch-extract missing recent multi-sport workouts & briefs and mirror to Drive
  .\tools\dev.ps1 sport-overall [-Days 14] [-Copy] [-Pretty] Extract holistic multi-sport & recovery review (and optionally copy ai_brief)
  .\tools\dev.ps1 ai-brief [-Sport all|rowing|cycling|running|swimming|other|overall] [-ReportId <id> | -ReportFile <path>] [-Copy] [-Pretty]
                                                 Build compact ~5-8KB AI-ready brief JSON in logs/ai_brief_*.json
  .\tools\dev.ps1 ai-merge [-Sport all|...] [-ReportId <id> | -ReportFile <path>] [-AiFile <path>] [-NoSync]
                                                 Merge AI JSON (clipboard or -AiFile, BOM/fence safe) and sync to Drive
  .\tools\dev.ps1 review-prep [-RawFile <path>] [-LogFile <path>] [-Copy]
                                                 One-shot rowing review prep: sync Drive wellness + auto-extract report & ai_brief
  .\tools\dev.ps1 review-finish [-ReportId <id> | -ReportFile <path>] [-AiFile <path>] [-NoSync]
                                                 One-shot review finish: merge dual-edition AI JSON + rebuild index + sync Drive
  .\tools\dev.ps1 agy-queue [-QueueAction list|extract|sync|done] [-QueueFile <name> | -ReportId <id>] [-Copy] [-Reset]
                                                 Consume and auto-reconcile Drive agy_queue.json for local AGY reviews
  .\tools\dev.ps1 doctor [-OutDir <drive_root>] [-Strict]
                                                 Run read-only full-stack health check (-Strict fails on WARN)
  .\tools\dev.ps1 gas [-GasAction status|login|bind|push|deploy|deployments|open] [-GasTarget coach|upload] [-ScriptId <id>] [-DeploymentId <id>] [-Message <desc>]
                                                 Push and deploy Google Apps Script projects locally via clasp
  .\tools\dev.ps1 test-unit                      Run offline protocol + UF2 unit tests (pytest)
  .\tools\dev.ps1 test-ble [-Mode all] [-BleTarget all|pf550|pm5|ftms|sync] [-Seconds 6]
  .\tools\dev.ps1 setup                          Create/update tools\.venv
"@ -ForegroundColor White
}

switch ($Command) {
    "setup"     { Invoke-Setup }
    "build"     { Invoke-Build }
    "verify"    { $null = Invoke-Verify }
    "board"     { Invoke-Board }
    "release"   { Invoke-Release }
    "releases"  { Invoke-Releases }
    "flash"     { Invoke-Flash }
    "monitor"   { Invoke-Monitor }
    "studio"    { Invoke-Studio -DefaultTab "lab" }
    "lab"       { Invoke-Lab }
    "coach"     { Invoke-Coach }
    "sync-coach" { Invoke-SyncCoach }
    "sync-raw"   { Invoke-SyncRaw }
    "daily-sync" { Invoke-DailySync }
    "pull"      { Invoke-Pull }
    "wellness"      { Invoke-Wellness }
    "wellness-init" { Invoke-WellnessInit }
    "sport-list"    { Invoke-SportList }
    "sport-extract" { Invoke-SportExtract }
    "sport-sync"    { Invoke-SportSync }
    "sport-overall" { Invoke-SportOverall }
    "ai-brief"      { Invoke-AiBrief }
    "ai-merge"      { Invoke-AiMerge }
    "review-prep"   { Invoke-ReviewPrep }
    "review-finish" { Invoke-ReviewFinish }
    "agy-queue"     { Invoke-AgyQueue }
    "doctor"        { Invoke-Doctor }
    "gas"           { Invoke-Gas }
    "test-ble"      { Invoke-TestBle }
    "test-unit" { Invoke-TestUnit }
    default     { Show-Help }
}
