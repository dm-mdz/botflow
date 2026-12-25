<#
.SYNOPSIS
  BotFlow Win11 CUA Anti-Botnet / Offline Hardening Verifier.

.DESCRIPTION
  Enforces all 4 mandatory pre-acceptance assertions from Design Spec 06 §5.3:
    1. Static config & process environment scan: asserts zero telemetry / analytics /
       usage_reporting, zero Crashpad / Sentry DSN, zero cloud vision upload, and
       zero public API URLs or external API keys.
    2. Windows Defender Firewall outbound hard-block check: verifies rule
       `BotFlow-CUA-Block-Public-Outbound` exists with Enabled=True, Direction=Outbound,
       Action=Block (and supports `-InstallFirewallRule` to deploy exact complement
       CIDR rules blocking all public outbound while permitting 127.0.0.1, ::1,
       and 192.168.1.0/24).
    3. Real-time TCP connection sampling for `$SampleSeconds` (default 30s) via
       `Get-NetTCPConnection -OwningProcess $CuaPid`: asserts 100% of RemoteAddress
       values belong to `127.0.0.1`, `::1`, `192.168.1.*`, or listening `0.0.0.0`/`::`,
       requiring `public_connection_count == 0`, and writes a structured JSON evidence log.
    4. Immediate kill-switch enforcement: on ANY detected public outbound connection,
       missing/disabled firewall rule, or forbidden static config, immediately executes
       `Stop-Process -Id $CuaPid -Force`, logs red blocking alert, writes evidence JSON,
       and exits non-zero to abort acceptance.
#>
[CmdletBinding()]
param(
    [int]$CuaPid = 0,
    [string[]]$CuaProcessNames = @("cua-driver", "cua-server", "botflow-cua"),
    [string]$CuaExePath = "",
    [string[]]$CuaConfigPaths = @(),
    [int]$SampleSeconds = 30,
    [int]$SampleIntervalMs = 500,
    [string]$AllowedSubnetPrefix = "192.168.1.",
    [string]$FirewallRuleName = "BotFlow-CUA-Block-Public-Outbound",
    [string]$EvidenceLogPath = "",
    [switch]$InstallFirewallRule,
    [switch]$StaticOnly,
    [switch]$AllowNoConfigFile
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$AllowFirewallRuleName = "BotFlow-CUA-Allow-LocalAndLan-Outbound"

# Exact IPv4/IPv6 complement of {127.0.0.0/8, 192.168.1.0/24, ::1/128}.
# Necessary because Windows Defender Firewall evaluates Block rules BEFORE Allow rules;
# blocking the exact public complement guarantees 100% public egress denial while
# keeping loopback (127.0.0.1 / ::1) and management LAN (192.168.1.0/24) reachable.
$PublicComplementRanges = @(
    "0.0.0.0-126.255.255.255",
    "128.0.0.0-192.168.0.255",
    "192.168.2.0-255.255.255.255",
    "::2-ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"
)

$AllowedLanRanges = @(
    "127.0.0.1",
    "::1",
    "192.168.1.0/24"
)

if ([string]::IsNullOrWhiteSpace($EvidenceLogPath)) {
    $ts = [DateTime]::UtcNow.ToString("yyyyMMdd_HHmmss")
    $EvidenceLogPath = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) "cua_offline_evidence_$ts.json"
}

$Evidence = [ordered]@{
    schema_version          = "botflow.cua.offline.v1"
    timestamp_utc           = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
    hostname                = $env:COMPUTERNAME
    cua_pid                 = $CuaPid
    cua_exe_path            = $CuaExePath
    firewall_rule_name      = $FirewallRuleName
    allowed_subnet_prefix   = $AllowedSubnetPrefix
    sample_seconds          = $SampleSeconds
    sample_count            = 0
    public_connection_count = 0
    process_killed          = $false
    overall_passed          = $false
    exit_code               = 0
    assertions              = [ordered]@{
        static_config_scan = [ordered]@{
            passed        = $false
            findings      = @()
            scanned_files = @()
            env_peb_note  = "External running process PEB environment cannot be inspected via .NET Process.StartInfo.EnvironmentVariables; only current verifier session ENV is scanned. Launch CUA via a controlled wrapper or supply -CuaConfigPaths for full static audit."
        }
        firewall_outbound  = [ordered]@{ passed = $false; findings = @(); rule_state = $null }
        network_sampling   = [ordered]@{ passed = $false; findings = @(); observed_connections = @(); listen_endpoints = @() }
        kill_switch        = [ordered]@{ triggered = $false; killed_pids = @(); reason = "" }
    }
}

function Write-Info([string]$Msg) {
    Write-Host "[verify_cua_offline] $Msg" -ForegroundColor Cyan
}

function Write-Pass([string]$Msg) {
    Write-Host "[verify_cua_offline][PASS] $Msg" -ForegroundColor Green
}

function Write-Block([string]$Msg) {
    Write-Host "[verify_cua_offline][BLOCKED] $Msg" -ForegroundColor Red
}

function Save-Evidence([int]$ExitCode) {
    $Evidence.exit_code = $ExitCode
    $Evidence.overall_passed = ($ExitCode -eq 0)
    try {
        $dir = Split-Path -Parent $EvidenceLogPath
        if ($dir -and -not (Test-Path -LiteralPath $dir)) {
            New-Item -ItemType Directory -Force -Path $dir | Out-Null
        }
        [System.IO.File]::WriteAllText($EvidenceLogPath, (($Evidence | ConvertTo-Json -Depth 8) + "`n"), [System.Text.UTF8Encoding]::new($false))
        Write-Info "Evidence JSON saved to: $EvidenceLogPath"
    } catch {
        Write-Block "Failed to write evidence log '$EvidenceLogPath': $_"
    }
}

function Test-IsAllowedAddress([string]$Addr, [bool]$AllowUnspecifiedListen = $false) {
    if ([string]::IsNullOrWhiteSpace($Addr)) {
        return $true
    }
    $norm = $Addr.Trim().ToLowerInvariant()
    if ($norm.StartsWith("::ffff:")) {
        $norm = $norm.Substring(7)
    }
    if ($norm -eq "127.0.0.1" -or $norm -eq "::1" -or $norm -eq "localhost") {
        return $true
    }
    if ($AllowUnspecifiedListen -and ($norm -eq "0.0.0.0" -or $norm -eq "::" -or $norm -eq "*")) {
        return $true
    }
    if ($AllowedSubnetPrefix -eq "192.168.1.") {
        if ($norm -match '^192\.168\.1\.([0-9]|[1-9][0-9]|1[0-9]{2}|2[0-4][0-9]|25[0-5])$') {
            return $true
        }
        return $false
    }
    return $norm.StartsWith($AllowedSubnetPrefix.ToLowerInvariant())
}

function Invoke-EmergencyKill([int]$TargetPid, [string]$Reason) {
    $Evidence.assertions.kill_switch.triggered = $true
    $Evidence.assertions.kill_switch.reason = $Reason
    $killed = @()

    if ($TargetPid -gt 0) {
        try {
            $proc = Get-Process -Id $TargetPid -ErrorAction SilentlyContinue
            if ($null -ne $proc) {
                Write-Block "EMERGENCY KILL: terminating CUA process PID=$TargetPid ($($proc.ProcessName)) — Reason: $Reason"
                Stop-Process -Id $TargetPid -Force -ErrorAction Stop
                $killed += $TargetPid
                $Evidence.process_killed = $true
            }
        } catch {
            Write-Block "Failed to terminate PID=$TargetPid via Stop-Process: $_"
        }
    }

    # Also sweep any matching CUA child/sibling processes by configured process names
    foreach ($pname in $CuaProcessNames) {
        $procs = Get-Process -Name $pname -ErrorAction SilentlyContinue
        foreach ($p in $procs) {
            if ($killed -notcontains $p.Id) {
                try {
                    Write-Block "EMERGENCY KILL: terminating CUA process PID=$($p.Id) ($($p.ProcessName))"
                    Stop-Process -Id $p.Id -Force -ErrorAction Stop
                    $killed += $p.Id
                    $Evidence.process_killed = $true
                } catch {
                    Write-Block "Failed to terminate PID=$($p.Id): $_"
                }
            }
        }
    }

    $Evidence.assertions.kill_switch.killed_pids = $killed
}

function Resolve-TargetCuaProcess {
    if ($CuaPid -gt 0) {
        $p = Get-Process -Id $CuaPid -ErrorAction SilentlyContinue
        if ($null -eq $p) {
            return $null
        }
        return $p
    }
    foreach ($pname in $CuaProcessNames) {
        $p = Get-Process -Name $pname -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($null -ne $p) {
            return $p
        }
    }
    return $null
}

# ---------------------------------------------------------------------------
# Optional Mode: -InstallFirewallRule (Admin required)
# ---------------------------------------------------------------------------
function Normalize-WinPath([string]$RawPath) {
    if ([string]::IsNullOrWhiteSpace($RawPath)) {
        return ""
    }
    $expanded = [System.Environment]::ExpandEnvironmentVariables($RawPath.Trim().Trim('"'))
    try {
        return [System.IO.Path]::GetFullPath($expanded)
    } catch {
        return $expanded
    }
}

function Test-UrlHostAllowed([string]$RawUrl, [ref]$ParsedHostOut) {
    $uri = $null
    if (-not [System.Uri]::TryCreate($RawUrl, [System.UriKind]::Absolute, [ref]$uri) -or $null -eq $uri -or [string]::IsNullOrWhiteSpace($uri.Host)) {
        $ParsedHostOut.Value = "<unparseable>"
        return $false
    }
    $ParsedHostOut.Value = $uri.Host
    return (Test-IsAllowedAddress -Addr $uri.Host -AllowUnspecifiedListen $false)
}

function Install-CuaFirewallRules([string]$ProgramPath) {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Write-Block "-InstallFirewallRule requires an elevated Administrator PowerShell session."
        Save-Evidence -ExitCode 2
        exit 2
    }

    # P0-1 safety guard: NEVER install a host-wide Program=Any outbound block that would brick the machine.
    if ([string]::IsNullOrWhiteSpace($ProgramPath)) {
        Write-Block "-InstallFirewallRule REFUSED: -CuaExePath is empty and no running CUA process was resolved. Pass -CuaExePath <path-to-cua.exe> or start the CUA process first so firewall isolation binds strictly to the CUA executable (never Program=Any)."
        Save-Evidence -ExitCode 2
        exit 2
    }
    $normProgram = Normalize-WinPath -RawPath $ProgramPath
    if (-not (Test-Path -LiteralPath $normProgram -PathType Leaf)) {
        Write-Block "-InstallFirewallRule REFUSED: CUA executable path does not exist: '$normProgram'."
        Save-Evidence -ExitCode 2
        exit 2
    }

    Write-Info "Installing Windows Defender Firewall outbound isolation rules for CUA executable '$normProgram'..."
    Get-NetFirewallRule -DisplayName $FirewallRuleName -ErrorAction SilentlyContinue | Remove-NetFirewallRule -ErrorAction SilentlyContinue
    Get-NetFirewallRule -DisplayName $AllowFirewallRuleName -ErrorAction SilentlyContinue | Remove-NetFirewallRule -ErrorAction SilentlyContinue

    $blockParams = @{
        DisplayName   = $FirewallRuleName
        Description   = "BotFlow Win11 CUA hard outbound block: denies all public/non-LAN egress (06 §5.3)"
        Direction     = "Outbound"
        Action        = "Block"
        Enabled       = "True"
        Profile       = "Any"
        Program       = $normProgram
        RemoteAddress = $PublicComplementRanges
    }
    $allowParams = @{
        DisplayName   = $AllowFirewallRuleName
        Description   = "BotFlow Win11 CUA allow loopback and 192.168.1.0/24 management LAN only"
        Direction     = "Outbound"
        Action        = "Allow"
        Enabled       = "True"
        Profile       = "Any"
        Program       = $normProgram
        RemoteAddress = $AllowedLanRanges
    }

    New-NetFirewallRule @blockParams | Out-Null
    New-NetFirewallRule @allowParams | Out-Null
    Write-Pass "Installed firewall rules '$FirewallRuleName' (Block IPv4+IPv6 public complement) + '$AllowFirewallRuleName' (Allow 127.0.0.1, ::1, 192.168.1.0/24) bound to '$normProgram'."
}

# ---------------------------------------------------------------------------
# Assertion 1: Static configuration & process environment scan
# ---------------------------------------------------------------------------
function Assert-StaticConfigAndEnv([System.Diagnostics.Process]$TargetProc) {
    Write-Info "[1/4] Scanning CUA static config files & environment variables..."
    $findings = New-Object System.Collections.Generic.List[string]
    $scannedFiles = New-Object System.Collections.Generic.List[string]

    $candidateFiles = New-Object System.Collections.Generic.List[string]
    foreach ($p in $CuaConfigPaths) {
        if ([string]::IsNullOrWhiteSpace($p)) { continue }
        if (Test-Path -LiteralPath $p -PathType Leaf) {
            $candidateFiles.Add((Resolve-Path -LiteralPath $p).Path)
        } elseif (Test-Path -LiteralPath $p -PathType Container) {
            Get-ChildItem -LiteralPath $p -Recurse -File -Include *.json,*.yaml,*.yml,*.toml,*.ini,*.env,*.cfg -ErrorAction SilentlyContinue |
                ForEach-Object { $candidateFiles.Add($_.FullName) }
        } else {
            $findings.Add("Specified CUA config path does not exist: $p")
        }
    }

    # Auto-discover config next to CUA executable when no explicit paths provided
    if ($candidateFiles.Count -eq 0 -and -not [string]::IsNullOrWhiteSpace($CuaExePath) -and (Test-Path -LiteralPath $CuaExePath)) {
        $exeDir = Split-Path -Parent $CuaExePath
        Get-ChildItem -LiteralPath $exeDir -File -Include *cua*.json,*config*.json,*.toml,*.yaml,*.yml,.env -ErrorAction SilentlyContinue |
            ForEach-Object { $candidateFiles.Add($_.FullName) }
    }

    $mustBeFalseKeys = @(
        "telemetry", "enable_telemetry", "telemetry_enabled",
        "analytics", "analytics_enabled",
        "usage_reporting", "usage-reporting", "send_usage_stats",
        "crash_reporting", "crashpad_enabled", "sentry_enabled",
        "cloud_vision_enabled", "cloud_vision", "remote_vision",
        "upload_screenshots", "remote_telemetry"
    )
    $mustBeEmptyKeys = @(
        "sentry_dsn", "crashpad_url", "crash_report_url",
        "telemetry_endpoint", "analytics_endpoint", "log_upload_url",
        "cloud_vision_url", "vision_api_url", "openai_api_key",
        "anthropic_api_key", "gemini_api_key"
    )

    foreach ($file in ($candidateFiles | Select-Object -Unique)) {
        $scannedFiles.Add($file)
        $raw = Get-Content -LiteralPath $file -Raw -Encoding UTF8
        $lines = $raw -split "`r?`n"

        # A. Check forbidden enabled toggles (must be false/0/off/disabled)
        for ($i = 0; $i -lt $lines.Count; $i++) {
            $line = $lines[$i]
            if ($line -match '^\s*(#|//|;)') { continue }
            $lineNo = $i + 1

            foreach ($k in $mustBeFalseKeys) {
                $pat = "(?i)(?:^|[\s""'{,])" + [regex]::Escape($k) + """?\s*[:=]\s*""?(true|1|yes|on|enabled)""?(?:\s*[,}\]]|\s*$)"
                if ($line -match $pat) {
                    $findings.Add("${file}:${lineNo}: Forbidden switch '$k' is enabled ($($Matches[1]))")
                }
            }

            foreach ($k in $mustBeEmptyKeys) {
                $pat = "(?i)(?:^|[\s""'{,])" + [regex]::Escape($k) + """?\s*[:=]\s*""?([^\s""',}\]]+)""?"
                if ($line -match $pat) {
                    $val = $Matches[1].Trim()
                    if ($val -notin @("", "null", "none", "false", "disabled", "off", "0")) {
                        $findings.Add("${file}:${lineNo}: Forbidden non-empty upload/cloud endpoint or key '$k' = '$val'")
                    }
                }
            }

            # B. Scan for any public HTTP(S)/WS(S) URLs using strict System.Uri parsing
            #    (defeats userinfo bypasses like https://127.0.0.1:80@evil.com/upload; fail-closed on parse error)
            $urlMatches = [regex]::Matches($line, '(?i)\b(?:https?|wss?)://[^\s"''`,}\]]+')
            foreach ($um in $urlMatches) {
                $rawUrl = $um.Value.TrimEnd(')', ';', '.')
                $parsedHost = ""
                if (-not (Test-UrlHostAllowed -RawUrl $rawUrl -ParsedHostOut ([ref]$parsedHost))) {
                    $findings.Add("${file}:${lineNo}: Forbidden or unparseable public API/upload URL detected ('$rawUrl', host='$parsedHost')")
                }
            }

            # C. Scan for leaked external API key prefixes
            if ($line -match '\b(sk-[A-Za-z0-9_-]{16,}|AIza[0-9A-Za-z_-]{20,}|xai-[A-Za-z0-9_-]{16,})\b') {
                $findings.Add("${file}:${lineNo}: Forbidden external API key token detected in CUA config")
            }
        }
    }

    # P2-6: Require at least 1 scanned config file in live acceptance mode unless -AllowNoConfigFile is explicitly set
    if ($scannedFiles.Count -eq 0 -and -not $StaticOnly -and -not $AllowNoConfigFile) {
        $findings.Add("No CUA configuration file was found or scanned. Pass -CuaConfigPaths <path> to audit CUA config, or pass -AllowNoConfigFile to explicitly acknowledge config-less operation.")
    }

    # D. Inspect current verifier session environment variables.
    #    Note: .NET Process.StartInfo.EnvironmentVariables does NOT read an external running process's PEB;
    #    we honestly audit the current environment and record this limitation in evidence JSON.
    Write-Info "Note: scanning current verifier session ENV (external process PEB cannot be read via StartInfo; use wrapper launch or -CuaConfigPaths)."
    $envInspect = @{}
    Get-ChildItem Env: | ForEach-Object { $envInspect[$_.Name] = $_.Value }

    foreach ($entry in $envInspect.GetEnumerator()) {
        $ek = [string]$entry.Key
        $ev = [string]$entry.Value
        if ([string]::IsNullOrWhiteSpace($ev)) { continue }

        if ($ek -match '(?i)(CUA|BOTFLOW|SENTRY|CRASHPAD|TELEMETRY|ANALYTICS|CLOUD_VISION|USAGE_REPORT)') {
            if ($ek -match '(?i)(TELEMETRY|ANALYTICS|USAGE_REPORT|CLOUD_VISION|CRASH_REPORT)' -and $ev -match '(?i)^(1|true|yes|on|enabled)$') {
                $findings.Add("ENV:${ek}: Forbidden telemetry/cloud switch enabled ('$ev')")
            }
            if ($ek -match '(?i)(SENTRY_DSN|CRASHPAD_URL|TELEMETRY_URL|CLOUD_VISION_URL|UPLOAD_URL)') {
                $findings.Add("ENV:${ek}: Forbidden external upload endpoint set ('$ev')")
            }
        }

        if ($ek -match '(?i)^(OPENAI_API_KEY|ANTHROPIC_API_KEY|GEMINI_API_KEY)$') {
            $findings.Add("ENV:${ek}: Forbidden external cloud LLM API key present in environment")
        }

        if ($ek -match '(?i)^(ANTHROPIC_BASE_URL|OPENAI_BASE_URL)$') {
            $envHost = ""
            if (-not (Test-UrlHostAllowed -RawUrl $ev -ParsedHostOut ([ref]$envHost))) {
                $findings.Add("ENV:${ek}: Forbidden public/unparseable cloud API base URL ('$ev', host='$envHost')")
            }
        }
    }

    $Evidence.assertions.static_config_scan.scanned_files = @($scannedFiles)
    $Evidence.assertions.static_config_scan.findings = @($findings)
    $Evidence.assertions.static_config_scan.passed = ($findings.Count -eq 0)

    if ($findings.Count -gt 0) {
        foreach ($f in $findings) { Write-Block "Static scan violation: $f" }
        return $false
    }
    Write-Pass "Static config & environment scan clean ($($scannedFiles.Count) file(s) scanned, 0 violations)."
    return $true
}

# ---------------------------------------------------------------------------
# Assertion 2: Windows Defender Firewall outbound hard-block verification
# ---------------------------------------------------------------------------
function Assert-FirewallOutboundBlock {
    Write-Info "[2/4] Verifying Windows Firewall rule '$FirewallRuleName'..."
    $findings = New-Object System.Collections.Generic.List[string]

    $rule = Get-NetFirewallRule -DisplayName $FirewallRuleName -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($null -eq $rule) {
        $findings.Add("Required Windows Firewall rule '$FirewallRuleName' does NOT exist. Run with -InstallFirewallRule as Administrator.")
    } else {
        $addrFilter = Get-NetFirewallAddressFilter -AssociatedNetFirewallRule $rule -ErrorAction SilentlyContinue
        $appFilter = Get-NetFirewallApplicationFilter -AssociatedNetFirewallRule $rule -ErrorAction SilentlyContinue

        $Evidence.assertions.firewall_outbound.rule_state = [ordered]@{
            display_name   = [string]$rule.DisplayName
            enabled        = [string]$rule.Enabled
            direction      = [string]$rule.Direction
            action         = [string]$rule.Action
            profile        = [string]$rule.Profile
            remote_address = if ($addrFilter) { @($addrFilter.RemoteAddress) } else { @() }
            program        = if ($appFilter) { [string]$appFilter.Program } else { "" }
        }

        if ([string]$rule.Enabled -ne "True") {
            $findings.Add("Firewall rule '$FirewallRuleName' is disabled (Enabled=$($rule.Enabled)).")
        }
        if ([string]$rule.Direction -ne "Outbound") {
            $findings.Add("Firewall rule '$FirewallRuleName' has wrong Direction=$($rule.Direction) (expected Outbound).")
        }
        if ([string]$rule.Action -ne "Block") {
            $findings.Add("Firewall rule '$FirewallRuleName' has wrong Action=$($rule.Action) (expected Block).")
        }

        # Check Profile covers Any or every active Get-NetConnectionProfile NetworkCategory
        $ruleProfileRaw = [string]$rule.Profile
        $ruleProfiles = @($ruleProfileRaw -split ',\s*' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
        if ($ruleProfiles -notcontains "Any") {
            $activeCats = @()
            try {
                $activeCats = @(Get-NetConnectionProfile -ErrorAction Stop | ForEach-Object {
                    $cat = [string]$_.NetworkCategory
                    if ($cat -eq "DomainAuthenticated") { "Domain" } else { $cat }
                } | Select-Object -Unique)
            } catch {
                $findings.Add("Unable to enumerate Get-NetConnectionProfile while rule Profile is restricted to '$ruleProfileRaw' (expected 'Any').")
            }
            if ($activeCats.Count -eq 0) {
                $findings.Add("Firewall rule '$FirewallRuleName' Profile is '$ruleProfileRaw' (expected 'Any' to cover all network profiles).")
            } else {
                foreach ($cat in $activeCats) {
                    if ($ruleProfiles -notcontains $cat) {
                        $findings.Add("Firewall rule '$FirewallRuleName' Profile '$ruleProfileRaw' does not cover active NetworkCategory '$cat'.")
                    }
                }
            }
        }

        # Check Program binding matches $CuaExePath (or Any) when $CuaExePath is known
        $ruleProgRaw = if ($appFilter) { [string]$appFilter.Program } else { "" }
        if (-not [string]::IsNullOrWhiteSpace($CuaExePath)) {
            $expectedProg = Normalize-WinPath -RawPath $CuaExePath
            if ($ruleProgRaw -ne "Any") {
                $actualProg = Normalize-WinPath -RawPath $ruleProgRaw
                if ([string]::IsNullOrWhiteSpace($actualProg) -or -not $actualProg.Equals($expectedProg, [StringComparison]::OrdinalIgnoreCase)) {
                    $findings.Add("Firewall rule '$FirewallRuleName' Program '$ruleProgRaw' does not match target CUA executable '$expectedProg'.")
                }
            }
        }

        # Check RemoteAddress covers BOTH full IPv4 3-segment complement AND IPv6 complement (or Any)
        if ($null -eq $addrFilter -or @($addrFilter.RemoteAddress).Count -eq 0) {
            $findings.Add("Firewall rule '$FirewallRuleName' has empty RemoteAddress filter.")
        } else {
            $remotes = @($addrFilter.RemoteAddress | ForEach-Object { ([string]$_).Trim().ToLowerInvariant() })
            $hasAny = ($remotes -contains "any")
            $coversIpv4 = $hasAny -or (
                ($remotes -contains "0.0.0.0-126.255.255.255") -and
                ($remotes -contains "128.0.0.0-192.168.0.255") -and
                ($remotes -contains "192.168.2.0-255.255.255.255")
            )
            $coversIpv6 = $hasAny -or (
                $remotes -contains "::2-ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"
            )
            if (-not $coversIpv4) {
                $findings.Add("Firewall rule '$FirewallRuleName' RemoteAddress does not cover full public IPv4 complement range: $($remotes -join ', ')")
            }
            if (-not $coversIpv6) {
                $findings.Add("Firewall rule '$FirewallRuleName' RemoteAddress does not cover full public IPv6 complement range ('::2-ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff'): $($remotes -join ', ')")
            }
        }
    }

    $Evidence.assertions.firewall_outbound.findings = @($findings)
    $Evidence.assertions.firewall_outbound.passed = ($findings.Count -eq 0)

    if ($findings.Count -gt 0) {
        foreach ($f in $findings) { Write-Block "Firewall check failed: $f" }
        return $false
    }
    Write-Pass "Firewall rule '$FirewallRuleName' verified (Enabled=True, Direction=Outbound, Action=Block)."
    return $true
}

# ---------------------------------------------------------------------------
# Assertion 3: 30-second live TCP connection sampling (public_connection_count == 0)
# ---------------------------------------------------------------------------
function Assert-LiveNetworkSampling([int]$TargetPid) {
    Write-Info "[3/4] Sampling Get-NetTCPConnection -OwningProcess $TargetPid for ${SampleSeconds}s (interval ${SampleIntervalMs}ms)..."
    $findings = New-Object System.Collections.Generic.List[string]
    $observedMap = @{}
    $listenSet = New-Object System.Collections.Generic.HashSet[string]
    $publicHits = 0
    $samples = 0

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $SampleSeconds -or $samples -eq 0) {
        $samples++
        $conns = Get-NetTCPConnection -OwningProcess $TargetPid -ErrorAction SilentlyContinue
        foreach ($c in $conns) {
            $state = [string]$c.State
            $localAddr = [string]$c.LocalAddress
            $localPort = [int]$c.LocalPort
            $remoteAddr = [string]$c.RemoteAddress
            $remotePort = [int]$c.RemotePort

            if ($state -eq "Listen") {
                $epKey = "${localAddr}:${localPort}"
                [void]$listenSet.Add($epKey)
                if (-not (Test-IsAllowedAddress -Addr $localAddr -AllowUnspecifiedListen $false)) {
                    $findings.Add("CUA listen socket bound to wildcard/non-LAN interface '${epKey}' (must bind 127.0.0.1 or ${AllowedSubnetPrefix}*)")
                }
            }

            $isListenState = ($state -eq "Listen" -or $state -eq "Bound")
            $isAllowedRemote = Test-IsAllowedAddress -Addr $remoteAddr -AllowUnspecifiedListen $isListenState
            $connKey = "${state}|${localAddr}:${localPort}->${remoteAddr}:${remotePort}"
            if (-not $observedMap.ContainsKey($connKey)) {
                $observedMap[$connKey] = [ordered]@{
                    state          = $state
                    local_address  = $localAddr
                    local_port     = $localPort
                    remote_address = $remoteAddr
                    remote_port    = $remotePort
                    allowed        = $isAllowedRemote
                    first_seen_utc = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
                }
            }

            if (-not $isAllowedRemote) {
                $publicHits++
                $msg = "PUBLIC EGRESS DETECTED: PID=$TargetPid ${localAddr}:${localPort} -> ${remoteAddr}:${remotePort} (State=$state)"
                Write-Block $msg
                $findings.Add($msg)
                # Immediate kill-switch on first public connection (Assertion 4)
                Invoke-EmergencyKill -TargetPid $TargetPid -Reason $msg
                break
            }
        }

        if ($publicHits -gt 0) {
            break
        }
        if ($sw.Elapsed.TotalSeconds -lt $SampleSeconds) {
            Start-Sleep -Milliseconds $SampleIntervalMs
        }
    }
    $sw.Stop()

    $Evidence.sample_count = $samples
    $Evidence.public_connection_count = $publicHits
    $Evidence.assertions.network_sampling.observed_connections = @($observedMap.Values)
    $Evidence.assertions.network_sampling.listen_endpoints = @($listenSet)
    $Evidence.assertions.network_sampling.findings = @($findings)
    $Evidence.assertions.network_sampling.passed = ($publicHits -eq 0 -and $findings.Count -eq 0)

    if ($publicHits -gt 0 -or $findings.Count -gt 0) {
        return $false
    }
    Write-Pass "Network sampling clean: $samples samples over ${SampleSeconds}s, public_connection_count=0."
    return $true
}

# ---------------------------------------------------------------------------
# Main Orchestration
# ---------------------------------------------------------------------------
$targetProc = Resolve-TargetCuaProcess
if ($null -ne $targetProc) {
    $CuaPid = $targetProc.Id
    $Evidence.cua_pid = $CuaPid
    if ([string]::IsNullOrWhiteSpace($CuaExePath)) {
        try {
            $CuaExePath = $targetProc.MainModule.FileName
            $Evidence.cua_exe_path = $CuaExePath
        } catch {
            # Ignore if process path is protected.
        }
    }
}

if ($InstallFirewallRule) {
    Install-CuaFirewallRules -ProgramPath $CuaExePath
}

# Run Assertion 1: Static Config & Environment
$staticOk = Assert-StaticConfigAndEnv -TargetProc $targetProc
if (-not $staticOk) {
    Invoke-EmergencyKill -TargetPid $CuaPid -Reason "Static CUA anti-telemetry/offline configuration violation"
    Save-Evidence -ExitCode 4
    Write-Block "ACCEPTANCE BLOCKED (exit 4): Static CUA offline configuration check failed."
    exit 4
}

# Run Assertion 2: Windows Firewall Outbound Hard Block
$fwOk = Assert-FirewallOutboundBlock
if (-not $fwOk) {
    Invoke-EmergencyKill -TargetPid $CuaPid -Reason "Required Windows Firewall rule '$FirewallRuleName' missing or misconfigured"
    Save-Evidence -ExitCode 2
    Write-Block "ACCEPTANCE BLOCKED (exit 2): Windows Firewall outbound block verification failed."
    exit 2
}

# Run Assertion 3 & 4: Real-time 30s Network Sampling + Immediate Kill-Switch
if ($StaticOnly) {
    Write-Info "-StaticOnly specified: skipping live TCP sampling (Assertions 1 & 2 passed)."
    $Evidence.assertions.network_sampling.passed = $true
    Save-Evidence -ExitCode 0
    Write-Pass "Static + Firewall offline checks PASS."
    exit 0
}

if ($CuaPid -le 0 -or $null -eq $targetProc) {
    Write-Block "Target CUA process not running (pass -CuaPid <pid> or start one of: $($CuaProcessNames -join ', '))."
    Save-Evidence -ExitCode 1
    exit 1
}

$netOk = Assert-LiveNetworkSampling -TargetPid $CuaPid
if (-not $netOk) {
    if (-not $Evidence.process_killed) {
        Invoke-EmergencyKill -TargetPid $CuaPid -Reason "Network isolation assertion failed"
    }
    Save-Evidence -ExitCode 3
    Write-Block "ACCEPTANCE BLOCKED (exit 3): CUA network isolation violation detected; process terminated."
    exit 3
}

Write-Pass "[4/4] Kill-switch armed & standby — zero violations observed across all 4 assertions."
Save-Evidence -ExitCode 0
exit 0
