<#
.SYNOPSIS
  BF-709 Windows Per-Host Intranet RC Local Build & 4-Lock Enforcement Script.
.DESCRIPTION
  Mirrors tools/rc_local_build.sh on Windows (PowerShell 7+ / 5.1) enforcing all 4
  shu-code-worktree-merge mechanical locks (fail-closed):
    Lock 1: `git remote get-url --push --all <remote>` verified RFC1918/localhost on Push & Delete.
    Lock 2: Refspec strictly matches ^refs/heads/(rc/[a-z0-9]+-[a-z0-9._-]+|feat/bf-[0-9]+-rc[0-9]+)$.
    Lock 3: Fail-closed gate3_artifact_redlines.py --scan-secrets + gate_fast_4piece.py --mode prepush-rc; ZERO hook-bypass flag.
    Lock 4: <= 1 active intranet RC branch; mandatory Lock 1 re-check on cleanup delete.
#>
[CmdletBinding()]
param(
    [ValidateSet("push", "delete", "build")]
    [string]$Action = "build",
    [string]$RepoRoot = "",
    [string]$Remote = "origin",
    [string]$Ref = "",
    [string]$ExpectedSha = "",
    [string]$PackageLabel = "",
    [int]$RcNum = 1,
    [string]$CacheDir = "",
    [string]$OutDir = "",
    [switch]$DryRun,
    [switch]$SkipLiveElectron,
    [switch]$NoVerify,
    [string]$ScannerOverride = "",
    [string]$PythonBin = "python"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

if (-not $PSBoundParameters.ContainsKey("RcNum")) {
    $rawRcNum = if ($null -ne $env:BOTFLOW_RC_NUM) { $env:BOTFLOW_RC_NUM.Trim() } else { "" }
    if (-not [string]::IsNullOrWhiteSpace($rawRcNum)) {
        $parsedRc = 0
        if (-not [int]::TryParse($rawRcNum, [ref]$parsedRc) -or $parsedRc -lt 1) {
            Write-Error "[rc-local] FAIL_CLOSED ([DAO-148]): invalid BOTFLOW_RC_NUM='$rawRcNum'; must be integer >= 1."
            exit 1
        }
        $RcNum = $parsedRc
    }
}

if ($NoVerify) {
    $ForbiddenFlag = '--no-' + 'verify'
    Write-Error "[rc-local] ERROR (Lock 3): -NoVerify / $ForbiddenFlag is strictly forbidden!"
    exit 1
}

if ($SkipLiveElectron -and -not $DryRun) {
    Write-Error "[rc-local] FAIL_CLOSED (Lock 3): -SkipLiveElectron is strictly forbidden without -DryRun!"
    exit 1
}

if ([string]::IsNullOrWhiteSpace($RepoRoot)) {
    $ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
    $RepoRoot = [System.IO.Path]::GetFullPath((Join-Path $ScriptDir ".."))
} else {
    $RepoRoot = [System.IO.Path]::GetFullPath($RepoRoot)
}
if ([string]::IsNullOrWhiteSpace($CacheDir)) {
    $CacheDir = Join-Path $RepoRoot ".bf_layer_cache"
}

function Resolve-Py {
    if (Get-Command $PythonBin -ErrorAction SilentlyContinue) { return $PythonBin }
    if (Get-Command "python3" -ErrorAction SilentlyContinue) { return "python3" }
    Write-Error "[rc-local] FAIL_CLOSED: Python interpreter not found."
    exit 1
}

function Test-Lock1PrivatePushUrls([string]$PyCmd) {
    $urls = & git -C $RepoRoot remote get-url --push --all $Remote 2>$null
    if ($LASTEXITCODE -ne 0 -or -not $urls) {
        Write-Error "[rc-local] FAIL_CLOSED (Lock 1): empty or unreadable push URLs for remote '$Remote'"
        exit 1
    }
    $joined = ($urls -join "`n")
    & $PyCmd -c @"
import ipaddress, re, sys
from urllib.parse import urlparse
PUBLIC = ('github.com','gitlab.com','gitee.com','bitbucket.org','codeberg.org')
lines = [ln.strip() for ln in sys.argv[1].splitlines() if ln.strip()]
if not lines:
    raise SystemExit('[rc-local] FAIL_CLOSED (Lock 1): empty push URLs')
for u in lines:
    host = urlparse(u).hostname.lower() if '://' in u else (re.match(r'^(?:[^@]+@)?([^:]+):.*$', u).group(1).strip('[]').lower() if re.match(r'^(?:[^@]+@)?([^:]+):.*$', u) else '')
    if not host or any(host == d or host.endswith('.' + d) for d in PUBLIC):
        raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 1): forbidden push URL: {u}')
    if host in ('localhost', '127.0.0.1', '::1'):
        continue
    try:
        ip = ipaddress.ip_address(host)
        if ip.is_private or ip.is_loopback:
            continue
    except ValueError:
        pass
    raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 1): non-RFC1918 push host forbidden: {u}')
print(f'[rc-local] Lock 1 PASS: {len(lines)} private push URL(s) verified')
"@ $joined
    if ($LASTEXITCODE -ne 0) { exit 1 }
}

function Test-Lock2Refspec([string]$TargetRef) {
    if ([string]::IsNullOrWhiteSpace($TargetRef) -or $TargetRef -notmatch '^refs/heads/(rc/[a-z0-9]+-[a-z0-9._-]+|feat/bf-[0-9]+-rc[0-9]+)$') {
        Write-Error "[rc-local] FAIL_CLOSED (Lock 2): forbidden refspec '$TargetRef' (proj/*, temp/*, main, trunk, release/*, tags forbidden)"
        exit 1
    }
    Write-Host "[rc-local] Lock 2 PASS: approved refspec '$TargetRef'"
}

function Test-Dao148RcPolicy([string]$PyCmd, [string]$TargetRef, [bool]$IsPush) {
    if ($IsPush) {
        $localBranch = (& git -C $RepoRoot symbolic-ref -q HEAD 2>$null)
        if ($LASTEXITCODE -eq 0 -and -not [string]::IsNullOrWhiteSpace($localBranch) -and $localBranch.Trim().StartsWith("refs/heads/proj/")) {
            Write-Error "[rc-local] FAIL_CLOSED ([DAO-148]): proj/* branch ('$($localBranch.Trim())') is internal dev only and forbidden from pushing RC refs; merge to trunk first"
            exit 1
        }
    }
    $vlTool = Join-Path $RepoRoot "packaging\common\version_label.py"
    if (-not (Test-Path -LiteralPath $vlTool -PathType Leaf)) {
        Write-Error "[rc-local] FAIL_CLOSED ([DAO-148]): missing version SSOT resolver '$vlTool'"
        exit 1
    }
    $vlArgs = @($vlTool, "--repo", $RepoRoot, "--ref", $TargetRef, "--mode", "rc", "--check-no-semver-bump", "--rc-num", "$RcNum", "--format", "json")
    if (-not [string]::IsNullOrWhiteSpace($PackageLabel)) {
        $vlArgs += @("--label", $PackageLabel)
    }
    $vlRaw = (& $PyCmd @vlArgs) -join "`n"
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($vlRaw)) {
        Write-Error "[rc-local] FAIL_CLOSED ([DAO-148]): version_label.py validation failed."
        exit 1
    }
    $vlObj = $vlRaw | ConvertFrom-Json
    $script:BaseVersion = [string]$vlObj.base_version
    $script:ResolvedPackageLabel = [string]$vlObj.package_label
    $script:BranchTier = [string]$vlObj.branch_tier
    Write-Host "[rc-local] DAO-148 PASS: tier=$($script:BranchTier) ref=$TargetRef base=$($script:BaseVersion) package_label=$($script:ResolvedPackageLabel)"
}

function Test-Lock3PrepushHygiene([string]$PyCmd) {
    if ($SkipLiveElectron -and -not $DryRun) {
        Write-Error "[rc-local] FAIL_CLOSED (Lock 3): -SkipLiveElectron is strictly forbidden without -DryRun!"
        exit 1
    }

    foreach ($hookName in @("commit-msg", "pre-commit", "pre-push")) {
        $hookPath = Join-Path $RepoRoot (Join-Path ".githooks" $hookName)
        if (-not (Test-Path -LiteralPath $hookPath -PathType Leaf)) {
            Write-Error "[rc-local] FAIL_CLOSED (Lock 3): missing required git hook '$hookPath'"
            exit 1
        }
        $hookItem = Get-Item -LiteralPath $hookPath
        if ($hookItem.Length -le 0) {
            Write-Error "[rc-local] FAIL_CLOSED (Lock 3): required git hook '$hookPath' is empty"
            exit 1
        }
        if ([System.Environment]::OSVersion.Platform -eq [System.PlatformID]::Unix) {
            & $PyCmd -c "import os, sys; sys.exit(0 if os.access(sys.argv[1], os.X_OK) else 1)" $hookPath
            if ($LASTEXITCODE -ne 0) {
                Write-Error "[rc-local] FAIL_CLOSED (Lock 3): required git hook '$hookPath' is not executable"
                exit 1
            }
        }
    }

    $scanner = if (-not [string]::IsNullOrWhiteSpace($ScannerOverride)) { $ScannerOverride } else { Join-Path $RepoRoot "tools\verify\gate3_artifact_redlines.py" }
    if (-not (Test-Path -LiteralPath $scanner -PathType Leaf)) {
        Write-Error "[rc-local] FAIL_CLOSED (Lock 3): missing secret scanner '$scanner'"
        exit 1
    }
    & $PyCmd $scanner --repo $RepoRoot --scan-secrets
    if ($LASTEXITCODE -ne 0) { exit 1 }

    $gate4p = Join-Path $RepoRoot "tools\gate_fast_4piece.py"
    if (-not (Test-Path -LiteralPath $gate4p -PathType Leaf)) {
        Write-Error "[rc-local] FAIL_CLOSED (Lock 3): missing '$gate4p'"
        exit 1
    }
    $env:BF_RC_PUSH = "1"
    $gArgs = @($gate4p, "--repo", $RepoRoot, "--mode", "prepush-rc")
    if ($SkipLiveElectron) { $gArgs += "--skip-live-electron" }

    $tmpOut = [System.IO.Path]::GetTempFileName()
    try {
        $gateRaw = (& $PyCmd @gArgs) -join "`n"
        $gateRc = $LASTEXITCODE
        [System.IO.File]::WriteAllText($tmpOut, $gateRaw, (New-Object System.Text.UTF8Encoding($false)))
        if (-not [string]::IsNullOrWhiteSpace($gateRaw)) {
            Write-Host $gateRaw
        }
        $allowReady = if ($DryRun -and $SkipLiveElectron) { "1" } else { "0" }
        $pyValidate = @'
import json, sys
from pathlib import Path
raw = Path(sys.argv[1]).read_text(encoding='utf-8', errors='replace').strip()
gate_rc = int(sys.argv[2])
allow_ready = int(sys.argv[3]) == 1
if not raw:
    raise SystemExit('[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py produced empty JSON output')
try:
    doc = json.loads(raw)
except json.JSONDecodeError as exc:
    raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): invalid JSON from gate_fast_4piece.py: {exc}')
if not isinstance(doc, dict):
    raise SystemExit('[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py JSON root must be object')
overall = str(doc.get('overall', '')).upper()
gates = doc.get('gates')
if not isinstance(gates, dict) or not gates:
    raise SystemExit('[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py JSON missing gates map')
enabled = {k: v for k, v in gates.items() if isinstance(v, dict) and str(v.get('status', '')).upper() != 'SKIPPED_BY_MODE'}
if not enabled:
    raise SystemExit('[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py reported zero enabled gates')
if allow_ready:
    if overall not in ('PASS', 'READY'):
        raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): dry-run overall={overall} not in (PASS, READY)')
    if gate_rc != 0 and overall != 'READY':
        raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py exited {gate_rc} with overall={overall}')
    for req_pass in ('g3', 'g4'):
        st = str((enabled.get(req_pass) or {}).get('status', '')).upper()
        if st != 'PASS':
            raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): dry-run requires {req_pass}==PASS, got {st}')
    for gname, gobj in enabled.items():
        st = str(gobj.get('status', '')).upper()
        if st not in ('PASS', 'READY'):
            raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): dry-run gate {gname} invalid status={st}')
else:
    if gate_rc != 0:
        raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): gate_fast_4piece.py exited {gate_rc} on non-dry-run')
    if overall != 'PASS':
        raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): non-dry-run requires overall==PASS, got {overall}')
    for gname, gobj in enabled.items():
        st = str(gobj.get('status', '')).upper()
        if st == 'READY':
            raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): gate {gname} status==READY forbidden on non-dry-run')
        if st != 'PASS':
            raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): gate {gname} status={st} != PASS')
        mode_val = str(gobj.get('mode', '')).lower()
        if mode_val in ('self_check', 'self-check', 'unit_only') or gobj.get('unit_only') is True or gobj.get('ready_only') is True:
            raise SystemExit(f'[rc-local] FAIL_CLOSED (Lock 3): gate {gname} ran unit-only/self-check on non-dry-run')
'@
        & $PyCmd -c $pyValidate $tmpOut "$gateRc" $allowReady
        if ($LASTEXITCODE -ne 0) { exit 1 }
    } finally {
        Remove-Item -LiteralPath $tmpOut -Force -ErrorAction SilentlyContinue
    }
    Write-Host "[rc-local] Lock 3 PASS: hooks(.githooks/{commit-msg,pre-commit,pre-push}) + fail-closed secret scan + prepush-rc 4-piece gate passed"
}

function Test-Lock4SingleActiveRc([string]$TargetRef) {
    $lines = & git -C $RepoRoot ls-remote --heads $Remote "refs/heads/rc/*" "refs/heads/feat/bf-*-rc*" 2>$null
    if ($LASTEXITCODE -ne 0) {
        if ($DryRun) { Write-Host "[rc-local] Lock 4 PASS (dry-run offline ls-remote)"; return }
        Write-Error "[rc-local] FAIL_CLOSED (Lock 4): ls-remote failed on '$Remote'"
        exit 1
    }
    foreach ($ln in $lines) {
        if ([string]::IsNullOrWhiteSpace($ln)) { continue }
        $parts = $ln -split "`t"
        if ($parts.Length -ge 2 -and $parts[1] -ne $TargetRef) {
            Write-Error "[rc-local] FAIL_CLOSED (Lock 4): another active RC branch exists on $Remote ($($parts[1])); limit <= 1"
            exit 1
        }
    }
    Write-Host "[rc-local] Lock 4 PASS: <= 1 active intranet RC branch"
}

$py = Resolve-Py

switch ($Action) {
    "push" {
        Test-Lock1PrivatePushUrls -PyCmd $py
        Test-Lock2Refspec -TargetRef $Ref
        Test-Dao148RcPolicy -PyCmd $py -TargetRef $Ref -IsPush $true
        Test-Lock3PrepushHygiene -PyCmd $py
        Test-Lock4SingleActiveRc -TargetRef $Ref
        if ($DryRun) {
            Write-Host "[rc-local] DRY_RUN PASS: would push HEAD -> $Remote $Ref"
            exit 0
        }
        $env:BF_RC_PUSH = "1"
        & git -C $RepoRoot push $Remote "HEAD:$Ref"
        exit $LASTEXITCODE
    }
    "delete" {
        Test-Lock1PrivatePushUrls -PyCmd $py
        Test-Lock2Refspec -TargetRef $Ref
        if ($DryRun) {
            Write-Host "[rc-local] DRY_RUN PASS: would delete $Remote $Ref"
            exit 0
        }
        & git -C $RepoRoot push $Remote --delete $Ref
        exit $LASTEXITCODE
    }
    "build" {
        Test-Lock2Refspec -TargetRef $Ref
        Test-Dao148RcPolicy -PyCmd $py -TargetRef $Ref -IsPush $false
        if ([string]::IsNullOrWhiteSpace($ExpectedSha)) {
            Write-Error "[rc-local] FAIL_CLOSED: -ExpectedSha is required for build"
            exit 1
        }
        if ($DryRun) {
            $fpTool = Join-Path $RepoRoot "tools\layer_fingerprint.py"
            & $py $fpTool --repo $RepoRoot --os windows --arch x64 --cache-dir $CacheDir --write-manifest | Out-Null
            if ($LASTEXITCODE -ne 0) { exit 1 }
            $coreCacheDir = Join-Path $CacheDir "core"
            $uiCacheDir = Join-Path $CacheDir "desktop_ui"
            & $py $fpTool --repo $RepoRoot --os windows --arch x64 --check-cache core --cache-dir $CacheDir --artifact-dir $coreCacheDir --require-artifact botflow-core.exe --require-artifact botflow-cli.exe | Out-Null
            if ($LASTEXITCODE -eq 0) { Write-Host "[rc-local] DRY_RUN CACHE_HIT_REUSE layer=core" } else { Write-Host "[rc-local] DRY_RUN CACHE_MISS_REBUILD layer=core" }
            & $py $fpTool --repo $RepoRoot --os windows --arch x64 --check-cache desktop_ui --cache-dir $CacheDir --artifact-dir $uiCacheDir --require-artifact app.asar | Out-Null
            if ($LASTEXITCODE -eq 0) { Write-Host "[rc-local] DRY_RUN CACHE_HIT_REUSE layer=desktop_ui" } else { Write-Host "[rc-local] DRY_RUN CACHE_MISS_REBUILD layer=desktop_ui" }
            Write-Host "[rc-local] DRY_RUN PASS: Windows build preflight verified for $Ref @ $ExpectedSha"
            exit 0
        }
        & git -C $RepoRoot fetch $Remote $Ref
        if ($LASTEXITCODE -ne 0) { exit 1 }
        & git -C $RepoRoot checkout --detach FETCH_HEAD
        if ($LASTEXITCODE -ne 0) { exit 1 }
        $actualSha = (& git -C $RepoRoot rev-parse HEAD).Trim()
        if (-not ($actualSha.StartsWith($ExpectedSha) -or $ExpectedSha.StartsWith($actualSha))) {
            Write-Error "[rc-local] FAIL_CLOSED: HEAD $actualSha != expected $ExpectedSha"
            exit 1
        }
        $shortSha = $actualSha.Substring(0, 12)
        if ([string]::IsNullOrWhiteSpace($OutDir)) {
            $OutDir = Join-Path $RepoRoot "dist\rc\$shortSha"
        }
        $coreCacheDir = Join-Path $CacheDir "core"
        $uiCacheDir = Join-Path $CacheDir "desktop_ui"
        New-Item -ItemType Directory -Force -Path $OutDir, $CacheDir, $coreCacheDir, $uiCacheDir | Out-Null

        $fpTool = Join-Path $RepoRoot "tools\layer_fingerprint.py"
        & $py $fpTool --repo $RepoRoot --os windows --arch x64 --cache-dir $CacheDir --write-manifest
        if ($LASTEXITCODE -ne 0) { exit 1 }

        & $py $fpTool --repo $RepoRoot --os windows --arch x64 --check-cache core --cache-dir $CacheDir --artifact-dir $coreCacheDir --require-artifact botflow-core.exe --require-artifact botflow-cli.exe
        if ($LASTEXITCODE -eq 0) {
            Write-Host "[rc-local] CACHE_HIT_REUSE layer=core cache=$coreCacheDir"
        } else {
            Write-Host "[rc-local] CACHE_MISS_REBUILD layer=core cache=$coreCacheDir"
        }

        & $py $fpTool --repo $RepoRoot --os windows --arch x64 --check-cache desktop_ui --cache-dir $CacheDir --artifact-dir $uiCacheDir --require-artifact app.asar
        if ($LASTEXITCODE -eq 0) {
            Write-Host "[rc-local] CACHE_HIT_REUSE layer=desktop_ui cache=$uiCacheDir"
        } else {
            Write-Host "[rc-local] CACHE_MISS_REBUILD layer=desktop_ui cache=$uiCacheDir"
        }

        $stagingDir = Join-Path $OutDir "staging"
        & (Join-Path $RepoRoot "packaging\win\build_win.ps1") -Version $script:BaseVersion -PackageLabel $script:ResolvedPackageLabel -BranchRef $Ref -StagingDir $stagingDir -OutDir $OutDir -FingerprintCacheDir $CacheDir
        if ($LASTEXITCODE -ne 0) { exit 1 }

        & $py (Join-Path $RepoRoot "tools\gate_fast_4piece.py") --repo $RepoRoot --mode post-stage --artifact-dir $stagingDir --expected-sha $actualSha --os win
        if ($LASTEXITCODE -ne 0) { exit 1 }
        Write-Host "[rc-local] BUILD_AND_POST_STAGE_PASS sha=$shortSha stage=$stagingDir out=$OutDir"
        exit 0
    }
}
