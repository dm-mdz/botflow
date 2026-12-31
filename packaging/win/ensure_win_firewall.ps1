<#
.SYNOPSIS
  Idempotently configure, verify, or remove the Windows Defender Firewall inbound UDP Allow rule
  for BotFlow's bundled afar-host.exe (BF-1146).
#>
[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA "Programs\BotFlow"),
    [switch]$Remove,
    [switch]$CheckOnly
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
$RuleName = "BotFlow Afar Host Inbound UDP"
$AfarHostExe = [System.IO.Path]::GetFullPath((Join-Path $InstallDir "resources\bin\afar-host.exe"))

function Test-IsElevated {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Format-RuleSummary($Rule) {
    $af = $Rule | Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue
    $pf = $Rule | Get-NetFirewallPortFilter -ErrorAction SilentlyContinue
    return ("Name={0} | Dir={1} | Act={2} | En={3} | Prof={4} | Proto={5} | Prog={6}" -f `
        $Rule.DisplayName, $Rule.Direction, $Rule.Action, $Rule.Enabled, $Rule.Profile, $pf.Protocol, $af.Program)
}

if ($CheckOnly.IsPresent) {
    $rules = @(Get-NetFirewallRule -DisplayName $RuleName -ErrorAction SilentlyContinue)
    if ($rules.Count -eq 0) {
        Write-Host "FIREWALL_RULE_MISSING: $RuleName"
        exit 1
    }
    foreach ($r in $rules) {
        $af = $r | Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue
        $pf = $r | Get-NetFirewallPortFilter -ErrorAction SilentlyContinue
        if ($r.Enabled -eq "True" -and $r.Direction -eq "Inbound" -and $r.Action -eq "Allow" `
            -and $pf.Protocol -eq "UDP" -and $af.Program -ieq $AfarHostExe) {
            Write-Host ("VERIFIED_RULE: " + (Format-RuleSummary $r))
            exit 0
        }
    }
    Write-Host "FIREWALL_RULE_MISMATCH: expected Program=$AfarHostExe Protocol=UDP Inbound Allow"
    exit 1
}

if (-not (Test-IsElevated)) {
    Write-Error "Administrator privileges are required to modify Windows Defender Firewall rules."
    exit 2
}

if ($Remove.IsPresent) {
    Get-NetFirewallRule -DisplayName $RuleName -ErrorAction SilentlyContinue | Remove-NetFirewallRule -ErrorAction SilentlyContinue
    Write-Host "REMOVED_RULE: $RuleName"
    exit 0
}

if (-not (Test-Path -LiteralPath $AfarHostExe -PathType Leaf)) {
    Write-Error "afar-host.exe not found at expected install path: $AfarHostExe"
    exit 1
}

Get-NetFirewallRule -DisplayName $RuleName -ErrorAction SilentlyContinue | Remove-NetFirewallRule -ErrorAction SilentlyContinue
New-NetFirewallRule `
    -DisplayName $RuleName `
    -Direction Inbound `
    -Action Allow `
    -Protocol UDP `
    -Program $AfarHostExe `
    -Profile Any `
    -Enabled True `
    -Description "Allow BotFlow Afar remote desktop host (afar-host.exe) inbound UDP (BF-1146)" | Out-Null

$verified = @(Get-NetFirewallRule -DisplayName $RuleName -ErrorAction Stop)
if ($verified.Count -ne 1) {
    Write-Error "Expected exactly 1 rule '$RuleName', found $($verified.Count)"
    exit 1
}
Write-Host ("VERIFIED_RULE: " + (Format-RuleSummary $verified[0]))
exit 0
