param(
  [switch]$Build
)

$ErrorActionPreference = 'Stop'

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$tabletRoot = Split-Path -Parent $scriptDir
$clientsRoot = Split-Path -Parent $tabletRoot
$repoRoot = Split-Path -Parent $clientsRoot
$desktopUiDir = Join-Path $clientsRoot 'desktop\ui'
$distDir = Join-Path $desktopUiDir 'dist'
$shimSrc = Join-Path $tabletRoot 'bridge\bf_tablet_host_shim.js'

$baselineRef = if ([string]::IsNullOrWhiteSpace($env:BOTFLOW_BASELINE_REF)) {
  'origin/feat/bf609-win-parity'
} else {
  $env:BOTFLOW_BASELINE_REF
}
$baseSha = (& git -C $repoRoot rev-parse --verify "${baselineRef}^{commit}" 2>$null)
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($baseSha)) {
  throw "Baseline ref '$baselineRef' not found. Run: git fetch origin feat/bf609-win-parity"
}
& git -C $repoRoot merge-base --is-ancestor $baselineRef HEAD
if ($LASTEXITCODE -ne 0) {
  throw "Stale baseline blocked: HEAD does not contain $baselineRef ($($baseSha.Substring(0, 8))). Rebase first."
}

if ($Build) {
  Push-Location $desktopUiDir
  try {
    npm run build
    if ($LASTEXITCODE -ne 0) {
      throw "desktop ui build failed with exit code $LASTEXITCODE"
    }
  } finally {
    Pop-Location
  }
}

if (-not (Test-Path $distDir)) {
  throw "desktop ui dist not found at $distDir. Run with -Build or build clients/desktop/ui first."
}
if (-not (Test-Path $shimSrc)) {
  throw "tablet host shim not found at $shimSrc"
}

$targets = @(
  (Join-Path $tabletRoot 'ios\Resources\desktop_ui'),
  (Join-Path $tabletRoot 'android\app\src\main\assets\desktop_ui')
)

foreach ($target in $targets) {
  if (Test-Path $target) {
    Remove-Item -Path $target -Recurse -Force
  }
  New-Item -ItemType Directory -Path $target -Force | Out-Null
  Copy-Item -Path (Join-Path $distDir '*') -Destination $target -Recurse -Force
  Copy-Item -Path $shimSrc -Destination (Join-Path $target 'bf_tablet_host_shim.js') -Force
  Write-Host "Synced desktop dist + shim -> $target"
}
