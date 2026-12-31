<#
.SYNOPSIS
  BotFlow Phase 3 Windows (x64) packaging pipeline & BF-261 dual-stage verifier.

.DESCRIPTION
  1. Normalizes all path arguments (`-StagingDir`, `-OutDir`, `-CoreBuildDir`) to
     absolute paths immediately after parameter parsing.
  2. Optionally builds C core (botflow-core.exe / botflow-cli.exe with full static
     MinGW flags including `-Wl,-Bstatic -lwinpthread -Wl,-Bdynamic`),
     Desktop UI + Electron shell, packs `resources/app.asar` via
     `@electron/asar`, and copies Electron runtime (`BotFlow.exe`) into `$StagingDir`.
  3. Enforces zero MinGW DLL leakage (`libgcc_s_seh-1.dll`, `libwinpthread-1.dll`,
     `libstdc++-6.dll`) via `objdump -p` plus PE binary scan fallback.
  4. Verifies `BotFlow.exe` uses PE `IMAGE_SUBSYSTEM_WINDOWS_GUI` (subsystem=2,
     no console black-window flash).
  5. Generates `resources/release-manifest.json` with SHA-256 digests for all
     `manifest.spec.json` required entries.
  6. Builds NSIS installer (`BotFlow-Setup-<ver>-x64.exe`), unpacks the `.exe` via
     `7z` for genuine Stage-2 post-pack verification (failing hard if `7z` is missing
     unless `-AllowZipStage2Fallback` is explicitly passed), and invokes
     `tools/check_arch.py --check-packaging win`.
#>
[CmdletBinding()]
param(
    [string]$Version = "",
    [string]$PackageLabel = "",
    [string]$BranchRef = "",
    [string]$Mode = "",
    [int]$RcNum = 1,
    [switch]$ShortSha,
    [string]$StagingDir = "",
    [string]$OutDir = "",
    [string]$CoreBuildDir = "",
    [string]$AfarHostBin = "",
    [string]$AfarViewerBin = "",
    [switch]$AllowMissingAfarViewer,
    [string]$ElectronDistDir = "",
    [string]$FingerprintCacheDir = "",
    [switch]$StageOnly,
    [switch]$SkipBuild,
    [switch]$SkipCoreBuild,
    [switch]$FastPack,
    [switch]$Clean,
    [switch]$SkipUiBuild,
    [switch]$AllowZipStage2Fallback,
    [string]$NsisBin = "makensis.exe",
    [string]$PythonBin = "python"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$EffectiveFastPack = $FastPack.IsPresent -or ($env:BOTFLOW_FAST_PACK -eq "1")
$EffectiveSkipUiBuild = $SkipUiBuild.IsPresent -or ($env:BOTFLOW_SKIP_UI_BUILD -eq "1")
$script:SwTotal = [System.Diagnostics.Stopwatch]::StartNew()
$script:SecCore = 0.0
$script:SecUi = 0.0
$script:SecNsis = 0.0
$script:SecVerify = 0.0

function Resolve-AbsPath([string]$RawPath) {
    if ([System.IO.Path]::IsPathRooted($RawPath)) {
        return [System.IO.Path]::GetFullPath($RawPath)
    }
    return [System.IO.Path]::GetFullPath((Join-Path (Get-Location).Path $RawPath))
}

$ScriptDir = [System.IO.Path]::GetFullPath((Split-Path -Parent $MyInvocation.MyCommand.Path))
$RepoRoot = [System.IO.Path]::GetFullPath((Join-Path $ScriptDir "..\.."))
$SpecPath = Join-Path $ScriptDir "manifest.spec.json"
$CheckArch = Join-Path $RepoRoot "tools\check_arch.py"
$NsisScript = Join-Path $ScriptDir "installer.nsi"
$CacertSrc = Join-Path $RepoRoot "packaging\common\cacert.pem"
$IconSrc = Join-Path $ScriptDir "botflow.ico"

if ([string]::IsNullOrWhiteSpace($StagingDir)) {
    $StagingDir = Join-Path $ScriptDir "staging"
}
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $ScriptDir "dist"
}
if ([string]::IsNullOrWhiteSpace($CoreBuildDir)) {
    $CoreBuildDir = Join-Path $RepoRoot "build\win-x64-release"
}

$StagingDir = Resolve-AbsPath -RawPath $StagingDir
$OutDir = Resolve-AbsPath -RawPath $OutDir
$CoreBuildDir = Resolve-AbsPath -RawPath $CoreBuildDir
if (-not [string]::IsNullOrWhiteSpace($AfarHostBin)) {
    $AfarHostBin = Resolve-AbsPath -RawPath $AfarHostBin
}
if (-not [string]::IsNullOrWhiteSpace($AfarViewerBin)) {
    $AfarViewerBin = Resolve-AbsPath -RawPath $AfarViewerBin
}
if (-not [string]::IsNullOrWhiteSpace($ElectronDistDir)) {
    $ElectronDistDir = Resolve-AbsPath -RawPath $ElectronDistDir
}

$ForbiddenDlls = @(
    "libgcc_s_seh-1.dll",
    "libwinpthread-1.dll",
    "libstdc++-6.dll"
)

function Write-Step([string]$Message) {
    Write-Host "[build_win] $Message" -ForegroundColor Cyan
}

function Write-Warn([string]$Message) {
    Write-Host "[build_win][WARN] $Message" -ForegroundColor Yellow
}

function Fail-Build([string]$Message) {
    Write-Host "[build_win][ERROR] $Message" -ForegroundColor Red
    exit 1
}

function Resolve-PythonCommand {
    if (Get-Command $PythonBin -ErrorAction SilentlyContinue) {
        return $PythonBin
    }
    if (Get-Command "python3" -ErrorAction SilentlyContinue) {
        return "python3"
    }
    Fail-Build "Python interpreter not found (tried '$PythonBin' and 'python3')."
}

function Get-PeHeaderInfo([string]$ExePath) {
    $bytes = [System.IO.File]::ReadAllBytes($ExePath)
    if ($bytes.Length -lt 0x40 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
        throw "Invalid PE header (missing MZ): $ExePath"
    }
    $peOff = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOff -lt 0 -or ($peOff + 24) -gt $bytes.Length) {
        throw "Corrupted PE offset in $ExePath"
    }
    if ($bytes[$peOff] -ne 0x50 -or $bytes[$peOff + 1] -ne 0x45 -or $bytes[$peOff + 2] -ne 0 -or $bytes[$peOff + 3] -ne 0) {
        throw "Missing PE signature in $ExePath"
    }
    $machine = [BitConverter]::ToUInt16($bytes, $peOff + 4)
    $optOff = $peOff + 24
    $optMagic = [BitConverter]::ToUInt16($bytes, $optOff)
    $subsystem = 0
    if (($optMagic -eq 0x20B -or $optMagic -eq 0x10B) -and ($optOff + 70) -le $bytes.Length) {
        $subsystem = [BitConverter]::ToUInt16($bytes, $optOff + 68)
    }
    return [PSCustomObject]@{
        Machine   = $machine
        OptMagic  = $optMagic
        Subsystem = $subsystem
        RawBytes  = $bytes
    }
}

function Test-NoForbiddenMingwDlls([string]$ExePath) {
    if (-not (Test-Path -LiteralPath $ExePath)) {
        Fail-Build "Required binary missing for DLL check: $ExePath"
    }

    $leaked = New-Object System.Collections.Generic.HashSet[string]([StringComparer]::OrdinalIgnoreCase)

    # 1. Preferred check: objdump -p import table inspection
    $objdump = Get-Command "objdump" -ErrorAction SilentlyContinue
    if ($null -ne $objdump) {
        $outLines = & $objdump.Source -p $ExePath 2>$null
        foreach ($line in $outLines) {
            if ($line -match 'DLL Name:\s*(\S+)') {
                $dllName = $Matches[1].Trim()
                foreach ($forb in $ForbiddenDlls) {
                    if ($dllName -ieq $forb) {
                        [void]$leaked.Add($forb)
                    }
                }
            }
        }
    }

    # 2. Secondary defense: raw ASCII/UTF-8 string scan inside binary + adjacent bin dir
    $peInfo = Get-PeHeaderInfo -ExePath $ExePath
    if ($peInfo.Machine -ne 0x8664) {
        Fail-Build "PE COFF Machine mismatch in '$ExePath': got 0x$($peInfo.Machine.ToString('X4')), expected 0x8664 (pe-x86-64)."
    }

    $latin1 = [System.Text.Encoding]::GetEncoding(28591).GetString($peInfo.RawBytes).ToLowerInvariant()
    foreach ($forb in $ForbiddenDlls) {
        if ($latin1.Contains($forb.ToLowerInvariant())) {
            [void]$leaked.Add($forb)
        }
        $sideBySide = Join-Path (Split-Path -Parent $ExePath) $forb
        if (Test-Path -LiteralPath $sideBySide) {
            [void]$leaked.Add($forb)
        }
    }

    if ($leaked.Count -gt 0) {
        $joined = ($leaked | Sort-Object) -join ", "
        Fail-Build "MinGW runtime DLL leak detected in '$ExePath': $joined. Link statically (-static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)."
    }
    Write-Step "DLL & PE-x64 check PASS: $ExePath"
}

function Test-AfarViewerNoBannedDlls([string]$ExePath) {
    if (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
        Fail-Build "BE-AUD-04 afar-viewer.exe missing for PE import ban check: $ExePath"
    }

    $peInfo = Get-PeHeaderInfo -ExePath $ExePath
    if ($peInfo.Machine -ne 0x8664) {
        Fail-Build "BE-AUD-04 PE COFF Machine mismatch in '$ExePath': got 0x$($peInfo.Machine.ToString('X4')), expected 0x8664 (pe-x86-64)."
    }

    # Resolve PE import inspector fail-closed: llvm-objdump -> objdump -> dumpbin
    $inspectorTool = $null
    $inspectorKind = ""
    foreach ($cand in @(
        @{ Kind = "objdump"; Name = "llvm-objdump"; Fallback = "C:\msys64\ucrt64\bin\llvm-objdump.exe" },
        @{ Kind = "objdump"; Name = "objdump";      Fallback = "C:\msys64\ucrt64\bin\objdump.exe" },
        @{ Kind = "dumpbin"; Name = "dumpbin";      Fallback = "" }
    )) {
        $cmd = Get-Command $cand.Name -ErrorAction SilentlyContinue
        if ($null -ne $cmd) {
            $inspectorTool = $cmd.Source
            $inspectorKind = $cand.Kind
            break
        }
        if (-not [string]::IsNullOrWhiteSpace($cand.Fallback) -and (Test-Path -LiteralPath $cand.Fallback -PathType Leaf)) {
            $inspectorTool = $cand.Fallback
            $inspectorKind = $cand.Kind
            break
        }
    }
    if ([string]::IsNullOrWhiteSpace($inspectorTool)) {
        Fail-Build "BE-AUD-04 cannot verify PE imports of '$ExePath': none of llvm-objdump, objdump, or dumpbin found on PATH."
    }

    $outLines = if ($inspectorKind -eq "dumpbin") {
        & $inspectorTool /imports $ExePath 2>$null
    } else {
        & $inspectorTool -p $ExePath 2>$null
    }
    if ($LASTEXITCODE -ne 0) {
        Fail-Build "BE-AUD-04 PE import inspection failed ($inspectorTool) on '$ExePath' (exit=$LASTEXITCODE)."
    }

    $bannedPattern = '(?i)(webview2loader|webkit|javascriptcore|libgcc_s|libstdc\+\+|libwinpthread|^qt[0-9]|^libqt[0-9])'
    $bannedHits = New-Object System.Collections.Generic.HashSet[string]([StringComparer]::OrdinalIgnoreCase)
    foreach ($line in $outLines) {
        $dllName = ""
        if ($inspectorKind -eq "dumpbin") {
            if ($line -match '^\s+(\S+\.dll)\s*$') { $dllName = $Matches[1].Trim() }
        } else {
            if ($line -match 'DLL Name:\s*(\S+)') { $dllName = $Matches[1].Trim() }
        }
        if (-not [string]::IsNullOrWhiteSpace($dllName) -and ($dllName -match $bannedPattern)) {
            [void]$bannedHits.Add($dllName)
        }
    }

    # Secondary raw PE scan + adjacent side-by-side DLL check
    $latin1 = [System.Text.Encoding]::GetEncoding(28591).GetString($peInfo.RawBytes).ToLowerInvariant()
    $rawBannedTokens = @("webview2loader.dll", "libwebkit", "javascriptcore", "libgcc_s_seh-1.dll", "libwinpthread-1.dll", "libstdc++-6.dll")
    foreach ($tok in $rawBannedTokens) {
        if ($latin1.Contains($tok)) {
            [void]$bannedHits.Add($tok)
        }
        if ($tok.EndsWith(".dll")) {
            $sideBySide = Join-Path (Split-Path -Parent $ExePath) $tok
            if (Test-Path -LiteralPath $sideBySide) {
                [void]$bannedHits.Add($tok)
            }
        }
    }

    if ($bannedHits.Count -gt 0) {
        $joined = ($bannedHits | Sort-Object) -join ", "
        Fail-Build "BE-AUD-04 banned DLL dependency detected in '$ExePath': $joined (WebView2Loader, WebKit, JavaScriptCore, MinGW runtime, and Qt are forbidden)."
    }
    Write-Step "BE-AUD-04 PE banned-DLL check PASS (WebView2Loader/WebKit/MinGW=0 via $(Split-Path -Leaf $inspectorTool)): $ExePath"
}

function Test-GuiSubsystemNoConsole([string]$GuiExePath) {
    if (-not (Test-Path -LiteralPath $GuiExePath)) {
        if ($StageOnly) {
            Write-Step "GUI executable '$GuiExePath' absent (-StageOnly minimal layout); skipping GUI subsystem check."
            return
        }
        Fail-Build "Required Electron GUI executable missing in staging directory: $GuiExePath"
    }

    $peInfo = Get-PeHeaderInfo -ExePath $GuiExePath
    if ($peInfo.Machine -ne 0x8664) {
        Fail-Build "'$GuiExePath' PE Machine is 0x$($peInfo.Machine.ToString('X4')) (expected 0x8664 pe-x86-64)."
    }
    if ($peInfo.Subsystem -ne 2) {
        Fail-Build "'$GuiExePath' PE Subsystem is $($peInfo.Subsystem) (expected 2 IMAGE_SUBSYSTEM_WINDOWS_GUI to prevent black console window)."
    }
    Write-Step "GUI Subsystem check PASS (PE header Subsystem=2): $GuiExePath"
}

function Initialize-BotFlowPeIconType {
    if (([System.Management.Automation.PSTypeName]'BotFlowPeIconTool').Type) {
        return
    }
    $csharp = @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;

public static class BotFlowPeIconTool
{
    private const uint LOAD_LIBRARY_AS_DATAFILE = 0x00000002;
    private static readonly IntPtr RT_ICON = new IntPtr(3);
    private static readonly IntPtr RT_GROUP_ICON = new IntPtr(14);
    private static readonly IntPtr RT_VERSION = new IntPtr(16);
    private const ushort LANG_EN_US = 1033;

    private delegate bool EnumResNameProc(IntPtr hModule, IntPtr lpszType, IntPtr lpszName, IntPtr lParam);
    private delegate bool EnumResLangProc(IntPtr hModule, IntPtr lpszType, IntPtr lpszName, ushort wIDLanguage, IntPtr lParam);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibraryExW(string lpFileName, IntPtr hFile, uint dwFlags);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool FreeLibrary(IntPtr hModule);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool EnumResourceNamesW(IntPtr hModule, IntPtr lpszType, EnumResNameProc lpEnumFunc, IntPtr lParam);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool EnumResourceLanguagesW(IntPtr hModule, IntPtr lpszType, IntPtr lpszName, EnumResLangProc lpEnumFunc, IntPtr lParam);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr FindResourceExW(IntPtr hModule, IntPtr lpType, IntPtr lpName, ushort wLanguage);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr LoadResource(IntPtr hModule, IntPtr hResInfo);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr LockResource(IntPtr hResData);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint SizeofResource(IntPtr hModule, IntPtr hResInfo);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr BeginUpdateResourceW(string pFileName, [MarshalAs(UnmanagedType.Bool)] bool bDeleteExistingResources);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool UpdateResourceW(IntPtr hUpdate, IntPtr lpType, IntPtr lpName, ushort wLanguage, byte[] lpData, uint cbData);

    [DllImport("kernel32.dll", EntryPoint = "UpdateResourceW", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DeleteResourceW(IntPtr hUpdate, IntPtr lpType, IntPtr lpName, ushort wLanguage, IntPtr lpData, uint cbData);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool EndUpdateResourceW(IntPtr hUpdate, [MarshalAs(UnmanagedType.Bool)] bool fDiscard);

    private sealed class ResId
    {
        public bool IsInt;
        public ushort IntId;
        public string StrName;
        public ushort Lang;
    }

    private sealed class IcoFrame
    {
        public byte[] DirEntry12;
        public byte[] Data;
        public string Sha256;
    }

    private static bool IsIntResource(IntPtr ptr)
    {
        return ((ulong)ptr.ToInt64() >> 16) == 0UL;
    }

    private static string Sha256Hex(byte[] data)
    {
        using (SHA256 sha = SHA256.Create())
        {
            byte[] hash = sha.ComputeHash(data);
            return BitConverter.ToString(hash).Replace("-", "").ToLowerInvariant();
        }
    }

    private static List<IcoFrame> ParseIco(string icoPath)
    {
        byte[] raw = File.ReadAllBytes(icoPath);
        if (raw.Length < 6)
        {
            throw new InvalidDataException("ICO file too small: " + icoPath);
        }
        ushort reserved = BitConverter.ToUInt16(raw, 0);
        ushort type = BitConverter.ToUInt16(raw, 2);
        ushort count = BitConverter.ToUInt16(raw, 4);
        if (reserved != 0 || type != 1 || count == 0)
        {
            throw new InvalidDataException(string.Format("Invalid ICO header in {0}: reserved={1} type={2} count={3}", icoPath, reserved, type, count));
        }
        if (raw.Length < 6 + count * 16)
        {
            throw new InvalidDataException("ICO directory truncated: " + icoPath);
        }
        List<IcoFrame> frames = new List<IcoFrame>(count);
        for (int i = 0; i < count; i++)
        {
            int entryOff = 6 + i * 16;
            uint size = BitConverter.ToUInt32(raw, entryOff + 8);
            uint imgOff = BitConverter.ToUInt32(raw, entryOff + 12);
            if (size == 0 || (long)imgOff + (long)size > raw.Length)
            {
                throw new InvalidDataException(string.Format("ICO frame {0} out of bounds (off={1}, size={2}, len={3})", i + 1, imgOff, size, raw.Length));
            }
            byte[] dir12 = new byte[12];
            Buffer.BlockCopy(raw, entryOff, dir12, 0, 12);
            byte[] data = new byte[size];
            Buffer.BlockCopy(raw, (int)imgOff, data, 0, (int)size);
            IcoFrame frame = new IcoFrame();
            frame.DirEntry12 = dir12;
            frame.Data = data;
            frame.Sha256 = Sha256Hex(data);
            frames.Add(frame);
        }
        return frames;
    }

    private static List<ResId> EnumResEntries(IntPtr hMod, IntPtr resType)
    {
        List<ResId> names = new List<ResId>();
        EnumResNameProc nameCb = delegate(IntPtr mod, IntPtr type, IntPtr name, IntPtr lp)
        {
            ResId r = new ResId();
            if (IsIntResource(name))
            {
                r.IsInt = true;
                r.IntId = (ushort)(name.ToInt64() & 0xFFFF);
            }
            else
            {
                r.IsInt = false;
                r.StrName = Marshal.PtrToStringUni(name);
            }
            names.Add(r);
            return true;
        };
        EnumResourceNamesW(hMod, resType, nameCb, IntPtr.Zero);
        GC.KeepAlive(nameCb);

        List<ResId> full = new List<ResId>();
        foreach (ResId n in names)
        {
            IntPtr namePtr = n.IsInt ? new IntPtr(n.IntId) : Marshal.StringToHGlobalUni(n.StrName);
            try
            {
                List<ushort> langs = new List<ushort>();
                EnumResLangProc langCb = delegate(IntPtr mod, IntPtr type, IntPtr name, ushort lang, IntPtr lp)
                {
                    langs.Add(lang);
                    return true;
                };
                EnumResourceLanguagesW(hMod, resType, namePtr, langCb, IntPtr.Zero);
                GC.KeepAlive(langCb);
                if (langs.Count == 0)
                {
                    ResId entry = new ResId();
                    entry.IsInt = n.IsInt;
                    entry.IntId = n.IntId;
                    entry.StrName = n.StrName;
                    entry.Lang = 0;
                    full.Add(entry);
                }
                else
                {
                    foreach (ushort lg in langs)
                    {
                        ResId entry = new ResId();
                        entry.IsInt = n.IsInt;
                        entry.IntId = n.IntId;
                        entry.StrName = n.StrName;
                        entry.Lang = lg;
                        full.Add(entry);
                    }
                }
            }
            finally
            {
                if (!n.IsInt && namePtr != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(namePtr);
                }
            }
        }
        return full;
    }

    private static byte[] ReadResBytes(IntPtr hMod, IntPtr resType, ResId entry)
    {
        IntPtr namePtr = entry.IsInt ? new IntPtr(entry.IntId) : Marshal.StringToHGlobalUni(entry.StrName);
        try
        {
            IntPtr hRes = FindResourceExW(hMod, resType, namePtr, entry.Lang);
            if (hRes == IntPtr.Zero)
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "FindResourceExW failed");
            }
            uint sz = SizeofResource(hMod, hRes);
            if (sz == 0)
            {
                throw new InvalidDataException("Empty PE resource");
            }
            IntPtr hLoad = LoadResource(hMod, hRes);
            if (hLoad == IntPtr.Zero)
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "LoadResource failed");
            }
            IntPtr pData = LockResource(hLoad);
            if (pData == IntPtr.Zero)
            {
                throw new InvalidOperationException("LockResource returned NULL");
            }
            byte[] buf = new byte[sz];
            Marshal.Copy(pData, buf, 0, (int)sz);
            return buf;
        }
        finally
        {
            if (!entry.IsInt && namePtr != IntPtr.Zero)
            {
                Marshal.FreeHGlobal(namePtr);
            }
        }
    }

    public static string EmbedIcon(string exePath, string icoPath)
    {
        List<IcoFrame> frames = ParseIco(icoPath);
        List<ResId> oldGroups;
        List<ResId> oldIcons;

        IntPtr hMod = LoadLibraryExW(exePath, IntPtr.Zero, LOAD_LIBRARY_AS_DATAFILE);
        if (hMod == IntPtr.Zero)
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(), "LoadLibraryExW failed for " + exePath);
        }
        try
        {
            oldGroups = EnumResEntries(hMod, RT_GROUP_ICON);
            oldIcons = EnumResEntries(hMod, RT_ICON);
        }
        finally
        {
            FreeLibrary(hMod);
        }

        IntPtr hUpd = BeginUpdateResourceW(exePath, false);
        if (hUpd == IntPtr.Zero)
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(), "BeginUpdateResourceW failed for " + exePath);
        }
        bool committed = false;
        try
        {
            DeleteResEntries(hUpd, RT_GROUP_ICON, oldGroups, "RT_GROUP_ICON");
            DeleteResEntries(hUpd, RT_ICON, oldIcons, "RT_ICON");

            byte[] grp = new byte[6 + frames.Count * 14];
            grp[0] = 0; grp[1] = 0;
            grp[2] = 1; grp[3] = 0;
            byte[] cntBytes = BitConverter.GetBytes((ushort)frames.Count);
            grp[4] = cntBytes[0]; grp[5] = cntBytes[1];

            for (int i = 0; i < frames.Count; i++)
            {
                ushort iconId = (ushort)(i + 1);
                if (!UpdateResourceW(hUpd, RT_ICON, new IntPtr(iconId), LANG_EN_US, frames[i].Data, (uint)frames[i].Data.Length))
                {
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "UpdateResourceW failed for RT_ICON #" + iconId);
                }
                int dstOff = 6 + i * 14;
                Buffer.BlockCopy(frames[i].DirEntry12, 0, grp, dstOff, 12);
                byte[] idBytes = BitConverter.GetBytes(iconId);
                grp[dstOff + 12] = idBytes[0];
                grp[dstOff + 13] = idBytes[1];
            }

            if (!UpdateResourceW(hUpd, RT_GROUP_ICON, new IntPtr(1), LANG_EN_US, grp, (uint)grp.Length))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "UpdateResourceW failed for RT_GROUP_ICON #1");
            }

            if (!EndUpdateResourceW(hUpd, false))
            {
                throw new Win32Exception(Marshal.GetLastWin32Error(), "EndUpdateResourceW commit failed for " + exePath);
            }
            committed = true;
            return string.Format("removed_groups={0} removed_icons={1} embedded_frames={2}", oldGroups.Count, oldIcons.Count, frames.Count);
        }
        finally
        {
            if (!committed)
            {
                EndUpdateResourceW(hUpd, true);
            }
        }
    }

    public static string VerifyEmbeddedIcon(string exePath, string icoPath)
    {
        List<IcoFrame> expected = ParseIco(icoPath);
        IntPtr hMod = LoadLibraryExW(exePath, IntPtr.Zero, LOAD_LIBRARY_AS_DATAFILE);
        if (hMod == IntPtr.Zero)
        {
            throw new Win32Exception(Marshal.GetLastWin32Error(), "LoadLibraryExW failed for " + exePath);
        }
        try
        {
            List<ResId> groups = EnumResEntries(hMod, RT_GROUP_ICON);
            List<ResId> icons = EnumResEntries(hMod, RT_ICON);
            if (groups.Count != 1)
            {
                throw new InvalidDataException(string.Format("Expected exactly 1 RT_GROUP_ICON in {0}, found {1}", exePath, groups.Count));
            }
            if (icons.Count != expected.Count)
            {
                throw new InvalidDataException(string.Format("Expected exactly {0} RT_ICON frames in {1}, found {2}", expected.Count, exePath, icons.Count));
            }

            byte[] grpBytes = ReadResBytes(hMod, RT_GROUP_ICON, groups[0]);
            if (grpBytes.Length < 6)
            {
                throw new InvalidDataException("RT_GROUP_ICON payload truncated in " + exePath);
            }
            ushort reserved = BitConverter.ToUInt16(grpBytes, 0);
            ushort type = BitConverter.ToUInt16(grpBytes, 2);
            ushort count = BitConverter.ToUInt16(grpBytes, 4);
            if (reserved != 0 || type != 1 || count != expected.Count || grpBytes.Length < 6 + count * 14)
            {
                throw new InvalidDataException(string.Format("Invalid GRPICONDIR in {0}: reserved={1} type={2} count={3} expected={4}", exePath, reserved, type, count, expected.Count));
            }

            Dictionary<ushort, ResId> iconById = new Dictionary<ushort, ResId>();
            foreach (ResId ic in icons)
            {
                if (!ic.IsInt)
                {
                    throw new InvalidDataException("Unexpected non-integer RT_ICON name: " + ic.StrName);
                }
                iconById[ic.IntId] = ic;
            }

            List<string> verifiedShas = new List<string>(count);
            for (int i = 0; i < count; i++)
            {
                ushort iconId = BitConverter.ToUInt16(grpBytes, 6 + i * 14 + 12);
                ResId iconEntry;
                if (!iconById.TryGetValue(iconId, out iconEntry))
                {
                    throw new InvalidDataException(string.Format("GRPICONDIR references missing RT_ICON ID {0}", iconId));
                }
                byte[] actualBytes = ReadResBytes(hMod, RT_ICON, iconEntry);
                string actualSha = Sha256Hex(actualBytes);
                if (!string.Equals(actualSha, expected[i].Sha256, StringComparison.OrdinalIgnoreCase))
                {
                    throw new InvalidDataException(string.Format("RT_ICON frame {0} (ID={1}) SHA-256 mismatch: actual={2} expected={3}", i + 1, iconId, actualSha, expected[i].Sha256));
                }
                verifiedShas.Add(actualSha.Substring(0, 8));
            }
            return string.Format("frames={0}/{1} shas=[{2}]", count, expected.Count, string.Join(",", verifiedShas));
        }
        finally
        {
            FreeLibrary(hMod);
        }
    }

    private static void DeleteResEntries(IntPtr hUpd, IntPtr resType, List<ResId> entries, string label) {
        foreach (ResId e in entries) {
            IntPtr p = e.IsInt ? new IntPtr(e.IntId) : Marshal.StringToHGlobalUni(e.StrName);
            try { if (!DeleteResourceW(hUpd, resType, p, e.Lang, IntPtr.Zero, 0)) throw new Win32Exception(Marshal.GetLastWin32Error(), "DeleteResourceW failed for " + label); }
            finally { if (!e.IsInt && p != IntPtr.Zero) Marshal.FreeHGlobal(p); }
        }
    }

    private static byte[] BuildVerBlock(string key, ushort wType, byte[] val, ushort wValLen, List<byte[]> children) {
        using (MemoryStream ms = new MemoryStream()) using (BinaryWriter bw = new BinaryWriter(ms)) {
            bw.Write((ushort)0); bw.Write(wValLen); bw.Write(wType); bw.Write(Encoding.Unicode.GetBytes(key + "\0"));
            while ((ms.Position & 3) != 0) bw.Write((byte)0);
            if (val != null && val.Length > 0) bw.Write(val);
            if (children != null) foreach (byte[] ch in children) { while ((ms.Position & 3) != 0) bw.Write((byte)0); bw.Write(ch); }
            byte[] buf = ms.ToArray(); byte[] lenB = BitConverter.GetBytes((ushort)buf.Length); buf[0] = lenB[0]; buf[1] = lenB[1];
            return buf;
        }
    }

    public static byte[] BuildVersionInfoBytes(string productName, string fileDesc, string fileVer, string prodVer, string companyName) {
        string[] segs = prodVer.Split('-')[0].Split('.'); ushort[] v = new ushort[4];
        for (int i = 0; i < 4 && i < segs.Length; i++) ushort.TryParse(segs[i], out v[i]);
        byte[] ffi = new byte[52];
        using (BinaryWriter bw = new BinaryWriter(new MemoryStream(ffi))) {
            bw.Write(0xFEEF04BDu); bw.Write(0x00010000u);
            bw.Write(((uint)v[0] << 16) | v[1]); bw.Write(((uint)v[2] << 16) | v[3]);
            bw.Write(((uint)v[0] << 16) | v[1]); bw.Write(((uint)v[2] << 16) | v[3]);
            bw.Write(0x0000003Fu); bw.Write(0u); bw.Write(0x00040004u); bw.Write(0x00000001u); bw.Write(0u); bw.Write(0u); bw.Write(0u);
        }
        string[,] pairs = new[,] { {"CompanyName", companyName}, {"FileDescription", fileDesc}, {"FileVersion", fileVer}, {"InternalName", productName}, {"OriginalFilename", productName + ".exe"}, {"ProductName", productName}, {"ProductVersion", prodVer} };
        List<byte[]> strBlocks = new List<byte[]>(pairs.GetLength(0));
        for (int i = 0; i < pairs.GetLength(0); i++) {
            string val = pairs[i, 1];
            strBlocks.Add(BuildVerBlock(pairs[i, 0], 1, Encoding.Unicode.GetBytes(val + "\0"), (ushort)(val.Length + 1), null));
        }
        byte[] sfi = BuildVerBlock("StringFileInfo", 1, null, 0, new List<byte[]> { BuildVerBlock("040904b0", 1, null, 0, strBlocks) });
        byte[] vfi = BuildVerBlock("VarFileInfo", 1, null, 0, new List<byte[]> { BuildVerBlock("Translation", 0, new byte[] { 0x09, 0x04, 0xB0, 0x04 }, 4, null) });
        return BuildVerBlock("VS_VERSION_INFO", 0, ffi, (ushort)ffi.Length, new List<byte[]> { sfi, vfi });
    }

    public static string StampVersionInfo(string exePath, string productName, string fileDesc, string fileVer, string prodVer, string companyName) {
        List<ResId> oldVers;
        IntPtr hMod = LoadLibraryExW(exePath, IntPtr.Zero, LOAD_LIBRARY_AS_DATAFILE);
        if (hMod == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error(), "LoadLibraryExW failed for " + exePath);
        try { oldVers = EnumResEntries(hMod, RT_VERSION); } finally { FreeLibrary(hMod); }
        byte[] verBytes = BuildVersionInfoBytes(productName, fileDesc, fileVer, prodVer, companyName);
        IntPtr hUpd = BeginUpdateResourceW(exePath, false);
        if (hUpd == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error(), "BeginUpdateResourceW failed for " + exePath);
        bool committed = false;
        try {
            DeleteResEntries(hUpd, RT_VERSION, oldVers, "RT_VERSION");
            if (!UpdateResourceW(hUpd, RT_VERSION, new IntPtr(1), LANG_EN_US, verBytes, (uint)verBytes.Length)) throw new Win32Exception(Marshal.GetLastWin32Error(), "UpdateResourceW failed for RT_VERSION #1");
            if (!EndUpdateResourceW(hUpd, false)) throw new Win32Exception(Marshal.GetLastWin32Error(), "EndUpdateResourceW commit failed for " + exePath);
            committed = true;
            return string.Format("removed_versions={0} ProductName={1} FileVersion={2} ProductVersion={3} bytes={4}", oldVers.Count, productName, fileVer, prodVer, verBytes.Length);
        } finally { if (!committed) EndUpdateResourceW(hUpd, true); }
    }
}
'@
    Add-Type -TypeDefinition $csharp -Language CSharp -ErrorAction Stop
}

function Set-BotFlowPeVersion([string]$GuiExePath, [string]$AppVersion) {
    if (-not (Test-Path -LiteralPath $GuiExePath -PathType Leaf)) { Fail-Build "Cannot stamp PE version; executable missing: $GuiExePath" }
    Initialize-BotFlowPeIconType
    $fileVer = if ((($AppVersion -split '-')[0].Split('.')).Count -ge 4) { $AppVersion } else { "$AppVersion.0" }
    Write-Step "Stamping PE RT_VERSION (ProductName=BotFlow, FileVersion=$fileVer, ProductVersion=$AppVersion) into '$GuiExePath'..."
    try { Write-Step "PE RT_VERSION stamp OK ($([BotFlowPeIconTool]::StampVersionInfo($GuiExePath, 'BotFlow', 'BotFlow', $fileVer, $AppVersion, 'BotFlow'))): $GuiExePath" }
    catch { Fail-Build "Failed to stamp PE RT_VERSION into '$GuiExePath': $($_.Exception.Message)" }
}

function Test-BotFlowPeVersion([string]$GuiExePath, [string]$ExpectedVersion, [string]$StageLabel = "Stage-1", [string[]]$CleanupOnFail = @()) {
    $fail = { param([string]$Msg) foreach ($p in $CleanupOnFail) { if (-not [string]::IsNullOrWhiteSpace($p) -and (Test-Path -LiteralPath $p)) { Remove-Item -LiteralPath $p -Recurse -Force -ErrorAction SilentlyContinue } }; Fail-Build $Msg }
    if (-not (Test-Path -LiteralPath $GuiExePath -PathType Leaf)) { & $fail "[$StageLabel] GUI executable missing for PE version verification: $GuiExePath" }
    $fvi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($GuiExePath)
    if ($fvi.ProductName -ne "BotFlow" -or $fvi.FileDescription -ne "BotFlow" -or $fvi.CompanyName -ne "BotFlow" -or [string]::IsNullOrWhiteSpace($fvi.ProductVersion) -or ($fvi.ProductVersion -notlike "*$ExpectedVersion*") -or [string]::IsNullOrWhiteSpace($fvi.FileVersion) -or ($fvi.FileVersion -notlike "$ExpectedVersion*")) {
        & $fail "[$StageLabel] PE RT_VERSION mismatch on '$GuiExePath': ProductName='$($fvi.ProductName)' FileDescription='$($fvi.FileDescription)' CompanyName='$($fvi.CompanyName)' ProductVersion='$($fvi.ProductVersion)' FileVersion='$($fvi.FileVersion)' (expected BotFlow / $ExpectedVersion)"
    }
    Write-Step "[$StageLabel] PE RT_VERSION check PASS (ProductName=$($fvi.ProductName), ProductVersion=$($fvi.ProductVersion), FileVersion=$($fvi.FileVersion)): $GuiExePath"
}

function Set-BotFlowPeIcon([string]$GuiExePath, [string]$IcoPath) {
    if (-not (Test-Path -LiteralPath $GuiExePath -PathType Leaf)) {
        Fail-Build "Cannot embed icon; executable missing: $GuiExePath"
    }
    if (-not (Test-Path -LiteralPath $IcoPath -PathType Leaf)) {
        Fail-Build "Cannot embed icon; ICO file missing: $IcoPath"
    }
    Initialize-BotFlowPeIconType
    Write-Step "Embedding product icon '$IcoPath' into PE resources of '$GuiExePath'..."
    try {
        $summary = [BotFlowPeIconTool]::EmbedIcon($GuiExePath, $IcoPath)
        Write-Step "PE icon embed OK ($summary): $GuiExePath"
    } catch {
        Fail-Build "Failed to embed PE icon into '$GuiExePath': $($_.Exception.Message)"
    }
}

function Test-BotFlowPeIcon([string]$GuiExePath, [string]$IcoPath, [string]$StageLabel = "Stage-1", [string[]]$CleanupOnFail = @()) {
    $failWithCleanup = {
        param([string]$Msg)
        foreach ($p in $CleanupOnFail) {
            if (-not [string]::IsNullOrWhiteSpace($p) -and (Test-Path -LiteralPath $p)) {
                Remove-Item -LiteralPath $p -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
        Fail-Build $Msg
    }

    if (-not (Test-Path -LiteralPath $GuiExePath -PathType Leaf)) {
        & $failWithCleanup "[$StageLabel] Required GUI executable missing for PE icon verification: $GuiExePath"
    }
    if (-not (Test-Path -LiteralPath $IcoPath -PathType Leaf)) {
        & $failWithCleanup "[$StageLabel] Reference product ICO missing for PE icon verification: $IcoPath"
    }
    Initialize-BotFlowPeIconType

    # 1. Verify PE RT_GROUP_ICON(14) & RT_ICON(3) frame count + per-frame SHA-256 match botflow.ico 1:1
    try {
        $verifySummary = [BotFlowPeIconTool]::VerifyEmbeddedIcon($GuiExePath, $IcoPath)
    } catch {
        & $failWithCleanup "[$StageLabel] PE RT_ICON verification FAILED for '$GuiExePath': $($_.Exception.Message)"
    }

    # 2. Verify PE Subsystem=2 (GUI, 0 black box) remains intact after icon embedding/unpacking
    $peInfo = Get-PeHeaderInfo -ExePath $GuiExePath
    if ($peInfo.Machine -ne 0x8664 -or $peInfo.Subsystem -ne 2) {
        & $failWithCleanup "[$StageLabel] PE header check FAILED for '$GuiExePath' (Machine=0x$($peInfo.Machine.ToString('X4')), Subsystem=$($peInfo.Subsystem); expected 0x8664 / 2)."
    }

    # 3. Verify Windows Shell ExtractAssociatedIcon succeeds and does NOT match Electron default atom (74d479ee)
    $forbiddenElectronAtomPrefix = "74d479ee"
    Add-Type -AssemblyName System.Drawing
    $extractedIcon = $null
    $extractedBmp = $null
    try {
        $extractedIcon = [System.Drawing.Icon]::ExtractAssociatedIcon($GuiExePath)
        if ($null -eq $extractedIcon -or $extractedIcon.Width -le 0 -or $extractedIcon.Height -le 0) {
            & $failWithCleanup "[$StageLabel] ExtractAssociatedIcon returned null or empty icon for '$GuiExePath'."
        }
        $sha = [System.Security.Cryptography.SHA256]::Create()
        try {
            $msIco = New-Object System.IO.MemoryStream
            try {
                $extractedIcon.Save($msIco)
                $icoSha = ([BitConverter]::ToString($sha.ComputeHash($msIco.ToArray())) -replace '-', '').ToLowerInvariant()
            } finally {
                $msIco.Dispose()
            }

            $extractedBmp = $extractedIcon.ToBitmap()
            $msPng = New-Object System.IO.MemoryStream
            try {
                $extractedBmp.Save($msPng, [System.Drawing.Imaging.ImageFormat]::Png)
                $pngSha = ([BitConverter]::ToString($sha.ComputeHash($msPng.ToArray())) -replace '-', '').ToLowerInvariant()
            } finally {
                $msPng.Dispose()
            }
        } finally {
            $sha.Dispose()
        }

        if ($icoSha.StartsWith($forbiddenElectronAtomPrefix, [StringComparison]::OrdinalIgnoreCase) -or
            $pngSha.StartsWith($forbiddenElectronAtomPrefix, [StringComparison]::OrdinalIgnoreCase)) {
            & $failWithCleanup "[$StageLabel] Forbidden Electron default atom icon ($forbiddenElectronAtomPrefix) detected in '$GuiExePath' (icoSha=$icoSha, pngSha=$pngSha)."
        }
        Write-Step "[$StageLabel] PE icon gate PASS ($verifySummary, Subsystem=2, ExtractAssociatedIcon=$($extractedIcon.Width)x$($extractedIcon.Height) ico=$($icoSha.Substring(0,8)) png=$($pngSha.Substring(0,8))): $GuiExePath"
    } finally {
        if ($null -ne $extractedBmp) { $extractedBmp.Dispose() }
        if ($null -ne $extractedIcon) { $extractedIcon.Dispose() }
    }
}

function Resolve-ElectronRuntimeDir([string]$ShellDir, [string]$UiDir, [string]$PythonCmd) {
    $candidates = @()
    if (-not [string]::IsNullOrWhiteSpace($ElectronDistDir)) {
        $candidates += $ElectronDistDir
    }
    if (-not [string]::IsNullOrWhiteSpace($env:BOTFLOW_ELECTRON_DIST_DIR)) {
        $candidates += (Resolve-AbsPath -RawPath $env:BOTFLOW_ELECTRON_DIST_DIR)
    }
    $candidates += @(
        (Join-Path $ShellDir "node_modules\electron\dist"),
        (Join-Path $UiDir "node_modules\electron\dist"),
        (Join-Path $RepoRoot "clients\desktop\node_modules\electron\dist"),
        (Join-Path $RepoRoot "node_modules\electron\dist")
    )
    $pnpmDir = Join-Path $RepoRoot "node_modules\.pnpm"
    if (Test-Path -LiteralPath $pnpmDir -PathType Container) {
        Get-ChildItem -LiteralPath $pnpmDir -Directory -Filter "electron@*" -ErrorAction SilentlyContinue | ForEach-Object {
            $candidates += (Join-Path $_.FullName "node_modules\electron\dist")
        }
    }
    foreach ($dir in $candidates) {
        if (-not [string]::IsNullOrWhiteSpace($dir) -and (Test-Path -LiteralPath (Join-Path $dir "electron.exe") -PathType Leaf)) {
            return $dir
        }
    }

    # Fallback: extract cached Electron win32-x64 zip under %LOCALAPPDATA%\electron\Cache
    if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        $cacheRoot = Join-Path $env:LOCALAPPDATA "electron\Cache"
        if (Test-Path -LiteralPath $cacheRoot -PathType Container) {
            $zipCand = Get-ChildItem -LiteralPath $cacheRoot -Recurse -File -Filter "electron-v*-win32-x64.zip" -ErrorAction SilentlyContinue |
                Sort-Object LastWriteTime -Descending | Select-Object -First 1
            if ($null -ne $zipCand) {
                $extractDir = Join-Path $OutDir "_electron_cache_dist"
                if (Test-Path -LiteralPath $extractDir) {
                    Remove-Item -LiteralPath $extractDir -Recurse -Force
                }
                New-Item -ItemType Directory -Force -Path $extractDir | Out-Null
                Write-Step "Extracting cached Electron zip '$($zipCand.FullName)' -> '$extractDir'..."
                & $PythonCmd -c "import sys, zipfile; z=zipfile.ZipFile(sys.argv[1]); z.extractall(sys.argv[2]); z.close()" $zipCand.FullName $extractDir
                if ($LASTEXITCODE -eq 0 -and (Test-Path -LiteralPath (Join-Path $extractDir "electron.exe") -PathType Leaf)) {
                    return $extractDir
                }
            }
        }
    }

    Fail-Build "Electron Windows x64 runtime ('electron.exe') not found. Install electron in clients/desktop/shell, cache electron-v*-win32-x64.zip in %LOCALAPPDATA%\electron\Cache, or pass -ElectronDistDir <dir>."
}

function Resolve-NsisCommand {
    $cmd = Get-Command $NsisBin -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { return $cmd.Source }
    if (Test-Path -LiteralPath $NsisBin -PathType Leaf) { return (Resolve-AbsPath -RawPath $NsisBin) }
    foreach ($cand in @(
        "C:\Program Files (x86)\NSIS\makensis.exe",
        "C:\Program Files\NSIS\makensis.exe"
    )) {
        if (Test-Path -LiteralPath $cand -PathType Leaf) { return $cand }
    }
    Fail-Build "NSIS compiler '$NsisBin' not found in PATH or standard Program Files install paths."
}

function Resolve-SevenZipCommand {
    $cmd = Get-Command "7z" -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { return $cmd.Source }
    foreach ($cand in @(
        "C:\msys64\ucrt64\bin\7z.exe",
        "C:\Program Files\7-Zip\7z.exe",
        "C:\Program Files (x86)\7-Zip\7z.exe"
    )) {
        if (Test-Path -LiteralPath $cand -PathType Leaf) { return $cand }
    }
    return $null
}

function Test-AppAsarContent([string]$AsarPath, [string]$PythonCmd, [string]$ExpectedVersion) {
    if (-not (Test-Path -LiteralPath $AsarPath -PathType Leaf)) {
        Fail-Build "Missing packaged archive: $AsarPath"
    }
    $pyScript = @'
import json, struct, sys

asar_path, expected_ver = sys.argv[1], sys.argv[2]
with open(asar_path, "rb") as f:
    raw = f.read(16)
    if len(raw) < 16:
        raise SystemExit("app.asar header truncated")
    _, header_size, _, json_size = struct.unpack("<IIII", raw)
    header_json = f.read(json_size).decode("utf-8")
    header = json.loads(header_json)
    data_offset = 8 + header_size

    def lookup(rel):
        node = header
        for part in rel.split("/"):
            files = node.get("files") if isinstance(node, dict) else None
            if not isinstance(files, dict) or part not in files:
                return None
            node = files[part]
        return node

    for req in ("package.json", "ui/index.html", "shell/common/electron-entry.js", "shell/common/preload-entry.cjs"):
        entry = lookup(req)
        if not isinstance(entry, dict) or "size" not in entry:
            raise SystemExit(f"app.asar missing required file: {req}")

    if lookup("shell/test") is not None:
        raise SystemExit("app.asar must not contain shell/test")
    shell_node = lookup("shell") or {}
    for name in (shell_node.get("files") or {}).keys():
        if name.startswith("vitest.config"):
            raise SystemExit(f"app.asar must not contain shell/{name}")

    pkg_entry = lookup("package.json")
    f.seek(data_offset + int(pkg_entry["offset"]))
    pkg = json.loads(f.read(int(pkg_entry["size"])).decode("utf-8"))
    if pkg.get("name") != "botflow-desktop":
        raise SystemExit(f"app.asar package.json name mismatch: {pkg.get('name')!r}")
    if pkg.get("productName") != "BotFlow":
        raise SystemExit(f"app.asar package.json productName mismatch: {pkg.get('productName')!r}")
    if pkg.get("type") != "module":
        raise SystemExit(f"app.asar package.json type mismatch: {pkg.get('type')!r}")
    if pkg.get("main") != "shell/common/electron-entry.js":
        raise SystemExit(f"app.asar package.json main mismatch: {pkg.get('main')!r}")
    if expected_ver and pkg.get("version") != expected_ver:
        raise SystemExit(f"app.asar package.json version mismatch: {pkg.get('version')!r} != {expected_ver!r}")

print("OK: app.asar verified (botflow-desktop, BotFlow, ui/index.html, electron-entry.js, preload-entry.cjs, 0 test artifacts)")
'@
    $pyScript | & $PythonCmd - $AsarPath $ExpectedVersion
    if ($LASTEXITCODE -ne 0) {
        Fail-Build "Post-pack app.asar self-check FAILED for '$AsarPath'."
    }
    Write-Step "app.asar self-check PASS: $AsarPath"
}

function Invoke-NativeBuilds([string]$PythonCmd) {
    Write-Step "Building Windows x64 C core, Electron runtime & app.asar..."

    $fpScript = Join-Path $RepoRoot "tools\layer_fingerprint.py"
    $useFpCache = (-not [string]::IsNullOrWhiteSpace($FingerprintCacheDir)) -and (Test-Path -LiteralPath $fpScript -PathType Leaf)
    $coreCacheDir = if ($useFpCache) { Join-Path $FingerprintCacheDir "core" } else { "" }
    $uiCacheDir = if ($useFpCache) { Join-Path $FingerprintCacheDir "desktop_ui" } else { "" }
    $coreCacheHit = $false
    $uiCacheHit = $false

    # 1. C Core (botflow-core.exe + botflow-cli.exe) with full static MinGW flags (zero DLL leakage)
    $swCore = [System.Diagnostics.Stopwatch]::StartNew()
    if ($Clean -and (Test-Path -LiteralPath $CoreBuildDir)) {
        Write-Step "-Clean active: removing core build directory '$CoreBuildDir'..."
        Remove-Item -LiteralPath $CoreBuildDir -Recurse -Force
    }
    if ($useFpCache) {
        New-Item -ItemType Directory -Force -Path $coreCacheDir, $uiCacheDir | Out-Null
        & $PythonCmd $fpScript --repo $RepoRoot --os windows --arch x64 `
            --check-cache core --cache-dir $FingerprintCacheDir --artifact-dir $coreCacheDir `
            --require-artifact botflow-core.exe --require-artifact botflow-cli.exe
        if ($LASTEXITCODE -eq 0) {
            $coreCacheHit = $true
            Write-Step "CACHE_HIT_REUSE layer=core dir=$coreCacheDir"
        } else {
            Write-Step "CACHE_MISS_REBUILD layer=core dir=$coreCacheDir"
        }
    }

    $existingCore = Get-ChildItem -Path $CoreBuildDir -Filter "botflow-core.exe" -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
    $existingCli = Get-ChildItem -Path $CoreBuildDir -Filter "botflow-cli.exe" -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($coreCacheHit) {
        Write-Step "Skipping CMake core build (verified layer_fingerprint cache hit)."
    } elseif ($SkipCoreBuild -and $null -ne $existingCore -and $null -ne $existingCli) {
        Write-Step "BF-709 -SkipCoreBuild active: reusing verified C11 binaries from $CoreBuildDir"
    } else {
        $cmakeCachePath = Join-Path $CoreBuildDir "CMakeCache.txt"
        if (-not (Test-Path -LiteralPath $cmakeCachePath -PathType Leaf)) {
            $staticLinkerFlags = "-static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic"
            $cmakeGenArgs = @()
            if (Get-Command "ninja" -ErrorAction SilentlyContinue) {
                $cmakeGenArgs = @("-G", "Ninja")
            }
            $compilerArgs = @()
            $ucrtClang = "C:\msys64\ucrt64\bin\clang.exe"
            if (Test-Path -LiteralPath $ucrtClang -PathType Leaf) {
                $compilerArgs = @("-DCMAKE_C_COMPILER=$($ucrtClang -replace '\\', '/')")
            } else {
                $clangCmd = Get-Command "clang" -ErrorAction SilentlyContinue
                if ($null -ne $clangCmd) {
                    $compilerArgs = @("-DCMAKE_C_COMPILER=$($clangCmd.Source -replace '\\', '/')")
                }
            }
            $launcherArgs = @()
            if ($env:BOTFLOW_NO_CCACHE -ne "1") {
                $sccacheCmd = Get-Command "sccache" -ErrorAction SilentlyContinue
                $ccacheCmd = Get-Command "ccache" -ErrorAction SilentlyContinue
                $ucrtCcache = "C:\msys64\ucrt64\bin\ccache.exe"
                if ($null -ne $sccacheCmd) {
                    $launcherArgs = @("-DCMAKE_C_COMPILER_LAUNCHER=$($sccacheCmd.Source -replace '\\', '/')")
                } elseif ($null -ne $ccacheCmd) {
                    $launcherArgs = @("-DCMAKE_C_COMPILER_LAUNCHER=$($ccacheCmd.Source -replace '\\', '/')")
                } elseif (Test-Path -LiteralPath $ucrtCcache -PathType Leaf) {
                    $launcherArgs = @("-DCMAKE_C_COMPILER_LAUNCHER=$($ucrtCcache -replace '\\', '/')")
                }
            }
            & cmake -S $RepoRoot -B $CoreBuildDir @cmakeGenArgs @compilerArgs @launcherArgs -DCMAKE_BUILD_TYPE=Release `
                "-DCMAKE_EXE_LINKER_FLAGS=$staticLinkerFlags"
            if ($LASTEXITCODE -ne 0) { Fail-Build "CMake configure failed." }
        } else {
            Write-Step "Incremental CMake core build: reusing existing '$CoreBuildDir' (pass -Clean to reconfigure)."
        }
        & cmake --build $CoreBuildDir --config Release --parallel --target botflow-core botflow-cli
        if ($LASTEXITCODE -ne 0) { Fail-Build "CMake build failed." }
    }
    $swCore.Stop()
    $script:SecCore = $swCore.Elapsed.TotalSeconds

    # 2. Prepare clean staging tree & copy Electron runtime as BotFlow.exe
    $uiDir = Join-Path $RepoRoot "packages\ui"
    $shellDir = Join-Path $RepoRoot "clients\desktop\shell"
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
    $electronDir = Resolve-ElectronRuntimeDir -ShellDir $shellDir -UiDir $uiDir -PythonCmd $PythonCmd

    if (Test-Path -LiteralPath $StagingDir) {
        Remove-Item -LiteralPath $StagingDir -Recurse -Force
    }
    New-Item -ItemType Directory -Force -Path $StagingDir | Out-Null
    Write-Step "Copying Electron runtime from '$electronDir' -> '$StagingDir'..."
    Copy-Item -Path (Join-Path $electronDir "*") -Destination $StagingDir -Recurse -Force
    $electronExe = Join-Path $StagingDir "electron.exe"
    $botflowExe = Join-Path $StagingDir "BotFlow.exe"
    if (Test-Path -LiteralPath $botflowExe) { Remove-Item -LiteralPath $botflowExe -Force }
    Move-Item -LiteralPath $electronExe -Destination $botflowExe -Force

    # Embed official product icon & RT_VERSION metadata into BotFlow.exe PE resources (P0 A04 + #3063)
    Set-BotFlowPeIcon -GuiExePath $botflowExe -IcoPath $IconSrc
    Set-BotFlowPeVersion -GuiExePath $botflowExe -AppVersion $Version

    # Remove default Electron demo asar if present
    $defaultAsar = Join-Path $StagingDir "resources\default_app.asar"
    if (Test-Path -LiteralPath $defaultAsar) { Remove-Item -LiteralPath $defaultAsar -Force }

    # 3. Copy C Core binaries (reusing verified cache on HIT; populating cache + sidecar on MISS)
    $binDir = Join-Path $StagingDir "resources\bin"
    New-Item -ItemType Directory -Force -Path $binDir | Out-Null

    if ($coreCacheHit) {
        foreach ($binName in @("botflow-core.exe", "botflow-cli.exe")) {
            $cachedBin = Join-Path $coreCacheDir $binName
            if (-not (Test-Path -LiteralPath $cachedBin -PathType Leaf)) {
                Fail-Build "Cached core binary missing on HIT: $cachedBin"
            }
            Copy-Item -LiteralPath $cachedBin -Destination (Join-Path $binDir $binName) -Force
        }
    } else {
        foreach ($binName in @("botflow-core.exe", "botflow-cli.exe")) {
            $cand = Get-ChildItem -Path $CoreBuildDir -Filter $binName -Recurse -File | Select-Object -First 1
            if ($null -eq $cand) {
                Fail-Build "Built binary not found: $binName under $CoreBuildDir"
            }
            Copy-Item -LiteralPath $cand.FullName -Destination (Join-Path $binDir $binName) -Force
            if ($useFpCache) {
                Copy-Item -LiteralPath $cand.FullName -Destination (Join-Path $coreCacheDir $binName) -Force
            }
        }
        if ($useFpCache) {
            & $PythonCmd $fpScript --repo $RepoRoot --os windows --arch x64 `
                --write-sidecar core --cache-dir $FingerprintCacheDir `
                --artifact (Join-Path $coreCacheDir "botflow-core.exe") `
                --artifact (Join-Path $coreCacheDir "botflow-cli.exe")
            if ($LASTEXITCODE -ne 0) { Fail-Build "BF-709 --write-sidecar core failed." }
        }
    }

    # Stage & SHA-256 verify bundled cua-driver.exe (BF-761 / BF-261)
    $stageCuaScript = Join-Path $RepoRoot "tools\stage_cua_driver.py"
    $cuaOut = Join-Path $binDir "cua-driver.exe"
    $cuaMetaOut = Join-Path $StagingDir ".cua_driver_meta.json"
    $cuaArgs = @($stageCuaScript, "--platform", "win32-x64", "--out", $cuaOut, "--meta-out", $cuaMetaOut)
    if (-not [string]::IsNullOrWhiteSpace($env:BOTFLOW_CUA_LOCAL_CACHE)) {
        $cuaArgs += @("--local-cache", $env:BOTFLOW_CUA_LOCAL_CACHE)
    }
    & $PythonCmd @cuaArgs | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $cuaOut -PathType Leaf)) {
        Fail-Build "BF-761 stage_cua_driver.py failed for win32-x64."
    }

    # Stage & fail-closed SHA-256 verify bundled afar-host.exe + .sha256 sidecar (BF-823)
    $afarSrc = $AfarHostBin
    if ([string]::IsNullOrWhiteSpace($afarSrc) -and -not [string]::IsNullOrWhiteSpace($env:BOTFLOW_AFAR_HOST_BIN)) {
        $afarSrc = Resolve-AbsPath -RawPath $env:BOTFLOW_AFAR_HOST_BIN
    }
    if ([string]::IsNullOrWhiteSpace($afarSrc)) {
        $afarCandidates = @(
            (Join-Path $CoreBuildDir "afar-host.exe"),
            (Join-Path $CoreBuildDir "bin\afar-host.exe"),
            (Join-Path $RepoRoot "third\afar-host\bin\win32-x64\afar-host.exe"),
            (Join-Path $RepoRoot "third\afar-host\win32-x64\afar-host.exe")
        )
        foreach ($candPath in $afarCandidates) {
            if (Test-Path -LiteralPath $candPath -PathType Leaf) {
                $afarSrc = $candPath
                break
            }
        }
    }
    if ([string]::IsNullOrWhiteSpace($afarSrc) -or -not (Test-Path -LiteralPath $afarSrc -PathType Leaf)) {
        Fail-Build "BF-823 missing win32-x64 afar-host.exe (v0.6.4). Pass -AfarHostBin <path> or set BOTFLOW_AFAR_HOST_BIN."
    }
    $stageAfarScript = Join-Path $RepoRoot "tools\stage_afar_host.py"
    $afarLockPath = Join-Path $RepoRoot "third\afar-host\source-lock.json"
    $afarOut = Join-Path $binDir "afar-host.exe"
    $afarShaOut = "$afarOut.sha256"
    $afarMetaOut = Join-Path $StagingDir ".afar_host_meta.json"
    & $PythonCmd $stageAfarScript --lock $afarLockPath --platform win32-x64 --src $afarSrc --out $afarOut --meta-out $afarMetaOut | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $afarOut -PathType Leaf) -or -not (Test-Path -LiteralPath $afarShaOut -PathType Leaf)) {
        Fail-Build "BF-823 stage_afar_host.py failed for win32-x64."
    }

    # BF-823 / BF-1066 / BE-AUD-04: Stage & fail-closed SHA-256 verify win32-x64 afar-viewer.exe + .sha256 sidecar into resources/bin/
    $viewerLockPath = Join-Path $RepoRoot "third\afar-viewer\source-lock.json"
    $viewerExplicit = (-not [string]::IsNullOrWhiteSpace($AfarViewerBin)) -or (-not [string]::IsNullOrWhiteSpace($env:BOTFLOW_AFAR_VIEWER_BIN))
    $viewerSrc = if (-not [string]::IsNullOrWhiteSpace($AfarViewerBin)) { $AfarViewerBin } elseif (-not [string]::IsNullOrWhiteSpace($env:BOTFLOW_AFAR_VIEWER_BIN)) { Resolve-AbsPath -RawPath $env:BOTFLOW_AFAR_VIEWER_BIN } else { "" }
    if ([string]::IsNullOrWhiteSpace($viewerSrc)) {
        $viewerCandidates = @(
            (Join-Path $RepoRoot "third\afar-viewer\bin\win32-x64\afar-viewer.exe"),
            (Join-Path $RepoRoot "third\afar-viewer\win32-x64\afar-viewer.exe"),
            (Join-Path $CoreBuildDir "afar-viewer.exe"),
            (Join-Path $CoreBuildDir "bin\afar-viewer.exe")
        )
        foreach ($vc in $viewerCandidates) {
            if (Test-Path -LiteralPath $vc -PathType Leaf) { $viewerSrc = $vc; break }
        }
    }
    if (-not [string]::IsNullOrWhiteSpace($viewerSrc)) {
        if (-not (Test-Path -LiteralPath $viewerSrc -PathType Leaf)) { Fail-Build "BE-AUD-04 missing win32-x64 afar-viewer.exe: $viewerSrc" }
        if (-not (Test-Path -LiteralPath $viewerLockPath -PathType Leaf)) { Fail-Build "BE-AUD-04 missing afar-viewer lock file: $viewerLockPath" }
        $viewerOut = Join-Path $binDir "afar-viewer.exe"
        $viewerShaOut = "$viewerOut.sha256"
        & $PythonCmd $stageAfarScript --lock $viewerLockPath --platform win32-x64 --src $viewerSrc --out $viewerOut | Out-Null
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $viewerOut -PathType Leaf) -or -not (Test-Path -LiteralPath $viewerShaOut -PathType Leaf)) {
            Fail-Build "BF-1066 stage_afar_host.py failed for win32-x64 afar-viewer.exe."
        }
        Test-AfarViewerNoBannedDlls -ExePath $viewerOut
    } elseif (Test-Path -LiteralPath $viewerLockPath -PathType Leaf) {
        if ($AllowMissingAfarViewer.IsPresent) {
            Write-Warn "BE-AUD-04 -AllowMissingAfarViewer active; skipping win32-x64 afar-viewer.exe."
        } else {
            Fail-Build "BE-AUD-04 missing win32-x64 afar-viewer.exe (locked by third\afar-viewer\source-lock.json). Pass -AfarViewerBin <path>, set BOTFLOW_AFAR_VIEWER_BIN, or pass -AllowMissingAfarViewer (dev only)."
        }
    } elseif ($viewerExplicit) {
        Fail-Build "BE-AUD-04 explicit afar-viewer.exe requested but missing lock file: $viewerLockPath"
    } else {
        Write-Warn "third\afar-viewer\source-lock.json absent and no afar-viewer.exe supplied; skipping afar-viewer.exe."
    }

    # Bundle Mozilla CA certificates for TLS proxy (BF-526: resolved as ../certs/cacert.pem from resources/bin)
    if (-not (Test-Path -LiteralPath $CacertSrc -PathType Leaf)) {
        Fail-Build "Missing bundled CA certificates: $CacertSrc"
    }
    $certsDir = Join-Path $StagingDir "resources\certs"
    New-Item -ItemType Directory -Force -Path $certsDir | Out-Null
    Copy-Item -LiteralPath $CacertSrc -Destination (Join-Path $certsDir "cacert.pem") -Force

    # Bundle Windows tray & app icon (D-P0-03: resources/icons/botflow.ico)
    if (-not (Test-Path -LiteralPath $IconSrc -PathType Leaf)) {
        Fail-Build "Missing Windows product icon: $IconSrc"
    }
    $iconsDir = Join-Path $StagingDir "resources\icons"
    New-Item -ItemType Directory -Force -Path $iconsDir | Out-Null
    Copy-Item -LiteralPath $IconSrc -Destination (Join-Path $iconsDir "botflow.ico") -Force

    # 4. Build Desktop UI + Electron shell and pack resources/app.asar (or reuse verified cache on HIT)
    $swUi = [System.Diagnostics.Stopwatch]::StartNew()
    $appAsarOut = Join-Path $StagingDir "resources\app.asar"
    if ($useFpCache) {
        & $PythonCmd $fpScript --repo $RepoRoot --os windows --arch x64 `
            --check-cache desktop_ui --cache-dir $FingerprintCacheDir --artifact-dir $uiCacheDir `
            --require-artifact app.asar
        if ($LASTEXITCODE -eq 0) {
            $uiCacheHit = $true
            Write-Step "CACHE_HIT_REUSE layer=desktop_ui dir=$uiCacheDir"
        } else {
            Write-Step "CACHE_MISS_REBUILD layer=desktop_ui dir=$uiCacheDir"
        }
    }

    if ($uiCacheHit) {
        $cachedAsar = Join-Path $uiCacheDir "app.asar"
        if (-not (Test-Path -LiteralPath $cachedAsar -PathType Leaf)) {
            Fail-Build "Cached desktop_ui app.asar missing on HIT: $cachedAsar"
        }
        Copy-Item -LiteralPath $cachedAsar -Destination $appAsarOut -Force
        Test-AppAsarContent -AsarPath $appAsarOut -PythonCmd $PythonCmd -ExpectedVersion $Version
    } else {
        $prebuiltUiIndex = Join-Path $uiDir "dist\index.html"
        $prebuiltShellEntry = Join-Path $shellDir "dist\common\electron-entry.js"
        if ($EffectiveSkipUiBuild -and (Test-Path -LiteralPath $prebuiltUiIndex -PathType Leaf) -and (Test-Path -LiteralPath $prebuiltShellEntry -PathType Leaf)) {
            Write-Step "Skipping UI & Electron shell npm build (-SkipUiBuild / BOTFLOW_SKIP_UI_BUILD=1; existing dist outputs found)."
        } else {
            Push-Location $uiDir
            try {
                & npm run build
                if ($LASTEXITCODE -ne 0) { Fail-Build "Desktop UI build failed." }
            } finally {
                Pop-Location
            }
            Push-Location $shellDir
            try {
                & npm run build
                if ($LASTEXITCODE -ne 0) { Fail-Build "Desktop shell build failed." }
            } finally {
                Pop-Location
            }
        }

        $asarWorkDir = Join-Path $OutDir "_app_asar_src"
        if (Test-Path -LiteralPath $asarWorkDir) {
            Remove-Item -LiteralPath $asarWorkDir -Recurse -Force
        }
        $asarUiDir = Join-Path $asarWorkDir "ui"
        $asarShellDir = Join-Path $asarWorkDir "shell"
        New-Item -ItemType Directory -Force -Path $asarUiDir | Out-Null
        New-Item -ItemType Directory -Force -Path $asarShellDir | Out-Null

        Copy-Item -Path (Join-Path $uiDir "dist\*") -Destination $asarUiDir -Recurse -Force
        Copy-Item -Path (Join-Path $shellDir "dist\*") -Destination $asarShellDir -Recurse -Force

        # Strip any test or vitest artifacts from packaged shell
        $asarShellTest = Join-Path $asarShellDir "test"
        if (Test-Path -LiteralPath $asarShellTest) { Remove-Item -LiteralPath $asarShellTest -Recurse -Force }
        Get-ChildItem -LiteralPath $asarShellDir -Filter "vitest.config.*" -ErrorAction SilentlyContinue | Remove-Item -Force

        # Ensure sandbox CJS preload entry & canonical shell/main.js wrapper are present
        $preloadSrc = Join-Path $shellDir "common\preload-entry.cjs"
        if (Test-Path -LiteralPath $preloadSrc -PathType Leaf) {
            $asarCommonDir = Join-Path $asarShellDir "common"
            New-Item -ItemType Directory -Force -Path $asarCommonDir | Out-Null
            Copy-Item -LiteralPath $preloadSrc -Destination (Join-Path $asarCommonDir "preload-entry.cjs") -Force
        }
        $asarMainJs = Join-Path $asarShellDir "main.js"
        if (-not (Test-Path -LiteralPath $asarMainJs -PathType Leaf) -and (Test-Path -LiteralPath (Join-Path $asarShellDir "common\main.js") -PathType Leaf)) {
            [System.IO.File]::WriteAllText($asarMainJs, "// BotFlow Desktop Shell canonical entrypoint wrapper (Windows x64 bundle).`nexport * from './common/main.js';`n", (New-Object System.Text.UTF8Encoding($false)))
        }

        # Generate clean production package.json matching Mac (D-P0-02: botflow-desktop -> %APPDATA%\botflow-desktop\data)
        $prodPkg = [ordered]@{
            name        = "botflow-desktop"
            productName = "BotFlow"
            version     = $Version
            private     = $true
            type        = "module"
            main        = "shell/common/electron-entry.js"
        }
        $prodPkgJson = ($prodPkg | ConvertTo-Json -Depth 3) + "`n"
        [System.IO.File]::WriteAllText((Join-Path $asarWorkDir "package.json"), $prodPkgJson, (New-Object System.Text.UTF8Encoding($false)))

        # Pre-pack assertions
        foreach ($reqRel in @("package.json", "ui\index.html", "shell\common\electron-entry.js", "shell\common\preload-entry.cjs")) {
            if (-not (Test-Path -LiteralPath (Join-Path $asarWorkDir $reqRel) -PathType Leaf)) {
                Fail-Build "Pre-pack app.asar staging missing required file: $reqRel"
            }
        }
        if (Test-Path -LiteralPath (Join-Path $asarWorkDir "shell\test")) {
            Fail-Build "Pre-pack app.asar staging must not contain shell\test."
        }

        Write-Step "Packing Electron application archive -> $appAsarOut"
        & npx --yes @electron/asar pack $asarWorkDir $appAsarOut
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $appAsarOut -PathType Leaf)) {
            Fail-Build "Failed to pack resources/app.asar via '@electron/asar'."
        }
        Remove-Item -LiteralPath $asarWorkDir -Recurse -Force -ErrorAction SilentlyContinue

        # Post-pack app.asar verification
        Test-AppAsarContent -AsarPath $appAsarOut -PythonCmd $PythonCmd -ExpectedVersion $Version

        if ($useFpCache) {
            Copy-Item -LiteralPath $appAsarOut -Destination (Join-Path $uiCacheDir "app.asar") -Force
            & $PythonCmd $fpScript --repo $RepoRoot --os windows --arch x64 `
                --write-sidecar desktop_ui --cache-dir $FingerprintCacheDir `
                --artifact (Join-Path $uiCacheDir "app.asar")
            if ($LASTEXITCODE -ne 0) { Fail-Build "BF-709 --write-sidecar desktop_ui failed." }
        }
    }
    $swUi.Stop()
    $script:SecUi = $swUi.Elapsed.TotalSeconds

    # 5. Copy built-in desktop plugins (BF-274/BF-275: include dao-*-flow, exclude demo workspace-notes)
    $pluginsSrcDir = Join-Path $RepoRoot "clients\desktop\plugins"
    $pluginsDstDir = Join-Path $StagingDir "resources\plugins"
    if (Test-Path -LiteralPath $pluginsDstDir) {
        Remove-Item -LiteralPath $pluginsDstDir -Recurse -Force
    }
    if (Test-Path -LiteralPath $pluginsSrcDir) {
        New-Item -ItemType Directory -Force -Path $pluginsDstDir | Out-Null
        Get-ChildItem -LiteralPath $pluginsSrcDir -Directory | Where-Object { $_.Name -ne "workspace-notes" } | ForEach-Object {
            Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $pluginsDstDir $_.Name) -Recurse -Force
        }
    }
}

function New-ReleaseManifest {
    Write-Step "Generating resources/release-manifest.json (SHA-256)..."
    $spec = Get-Content -LiteralPath $SpecPath -Raw -Encoding UTF8 | ConvertFrom-Json
    $manifestRel = if ($spec.release_manifest) { [string]$spec.release_manifest } else { "resources/release-manifest.json" }

    $filesMap = [ordered]@{}
    $missing = @()
    foreach ($entry in $spec.required_entries) {
        $rel = [string]$entry.path
        $full = Join-Path $StagingDir ($rel -replace '/', '\')
        if (-not (Test-Path -LiteralPath $full)) {
            $missing += $rel
            continue
        }
        $sha = (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash.ToLowerInvariant()
        $filesMap[$rel] = $sha
    }

    if ($missing.Count -gt 0) {
        Fail-Build "Staging directory missing required entries: $($missing -join ', ')"
    }
    foreach ($optRel in @("resources/bin/afar-viewer.exe", "resources/bin/afar-viewer.exe.sha256")) {
        $optFull = Join-Path $StagingDir ($optRel -replace '/', '\')
        if (Test-Path -LiteralPath $optFull -PathType Leaf) { $filesMap[$optRel] = (Get-FileHash -LiteralPath $optFull -Algorithm SHA256).Hash.ToLowerInvariant() }
    }

    $gitHeadSha = (& git -C $RepoRoot rev-parse HEAD 2>$null)
    if ($LASTEXITCODE -ne 0) { $gitHeadSha = "" } else { $gitHeadSha = $gitHeadSha.Trim() }
    $cuaMetaPath = Join-Path $StagingDir ".cua_driver_meta.json"
    $cuaInfo = [ordered]@{
        version        = ""
        probed_version = ""
        path           = "resources/bin/cua-driver.exe"
        sha256         = if ($filesMap.Contains("resources/bin/cua-driver.exe")) { $filesMap["resources/bin/cua-driver.exe"] } else { "" }
        license        = "MIT"
    }
    if (Test-Path -LiteralPath $cuaMetaPath -PathType Leaf) {
        $rawCua = Get-Content -LiteralPath $cuaMetaPath -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($rawCua.version) { $cuaInfo["version"] = [string]$rawCua.version }
        if ($rawCua.probed_version) { $cuaInfo["probed_version"] = [string]$rawCua.probed_version }
        if ($rawCua.license) { $cuaInfo["license"] = [string]$rawCua.license }
        Remove-Item -LiteralPath $cuaMetaPath -Force -ErrorAction SilentlyContinue
    }
    $afarMetaPath = Join-Path $StagingDir ".afar_host_meta.json"
    $afarInfo = [ordered]@{
        version        = "0.6.4"
        protocol       = "af_direct_proto_v6"
        path           = "resources/bin/afar-host.exe"
        sha256_sidecar = "resources/bin/afar-host.exe.sha256"
        sha256         = if ($filesMap.Contains("resources/bin/afar-host.exe")) { $filesMap["resources/bin/afar-host.exe"] } else { "" }
        license        = "Apache-2.0"
    }
    if (Test-Path -LiteralPath $afarMetaPath -PathType Leaf) {
        $rawAfar = Get-Content -LiteralPath $afarMetaPath -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($rawAfar.version) { $afarInfo["version"] = [string]$rawAfar.version }
        if ($rawAfar.protocol) { $afarInfo["protocol"] = [string]$rawAfar.protocol }
        if ($rawAfar.license) { $afarInfo["license"] = [string]$rawAfar.license }
        Remove-Item -LiteralPath $afarMetaPath -Force -ErrorAction SilentlyContinue
    }
    if ($filesMap.Contains("resources/bin/afar-host.exe") -and $afarInfo["sha256"] -ne $filesMap["resources/bin/afar-host.exe"]) {
        Fail-Build "BF-1146 release-manifest parity failure: afar_host.sha256 ($($afarInfo['sha256'])) != files['resources/bin/afar-host.exe'] ($($filesMap['resources/bin/afar-host.exe']))."
    }
    $manifestObj = [ordered]@{
        platform      = [string]$spec.platform
        version       = $Version
        package_label = $PackageLabel
        branch_tier   = $script:BranchTier
        branch_ref    = $script:ResolvedBranchRef
        git_sha       = $gitHeadSha
        generated_at  = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
        cua_driver    = $cuaInfo
        afar_host     = $afarInfo
        files         = $filesMap
    }

    $manifestOut = Join-Path $StagingDir ($manifestRel -replace '/', '\')
    $manifestParent = Split-Path -Parent $manifestOut
    if (-not (Test-Path -LiteralPath $manifestParent)) {
        New-Item -ItemType Directory -Force -Path $manifestParent | Out-Null
    }
    $manifestJson = ($manifestObj | ConvertTo-Json -Depth 5) + "`n"
    [System.IO.File]::WriteAllText($manifestOut, $manifestJson, (New-Object System.Text.UTF8Encoding($false)))
    Write-Step "Wrote $manifestOut ($($filesMap.Count) entries)."
}

function Test-FreshBaseline([string]$TargetRef = "HEAD") {
    $baselineRef = if ([string]::IsNullOrWhiteSpace($env:BOTFLOW_BASELINE_REF)) {
        "origin/feat/bf609-win-parity"
    } else {
        $env:BOTFLOW_BASELINE_REF
    }
    if (-not (Get-Command "git" -ErrorAction SilentlyContinue)) {
        Fail-Build "git executable not found; cannot verify baseline freshness against '$baselineRef'."
    }
    $baseSha = (& git -C $RepoRoot rev-parse --verify "${baselineRef}^{commit}" 2>$null)
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($baseSha)) {
        Fail-Build "Baseline ref '$baselineRef' not found. Run: git fetch origin feat/bf609-win-parity"
    }
    $targetSha = (& git -C $RepoRoot rev-parse --verify "${TargetRef}^{commit}" 2>$null)
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($targetSha)) {
        Fail-Build "Target ref '$TargetRef' cannot be resolved."
    }
    & git -C $RepoRoot merge-base --is-ancestor $baselineRef $TargetRef
    if ($LASTEXITCODE -ne 0) {
        Fail-Build "Stale baseline blocked! $TargetRef ($($targetSha.Substring(0, 8))) does not contain $baselineRef ($($baseSha.Substring(0, 8))). Rebase onto $baselineRef before packaging."
    }
    Write-Step "Baseline guard PASS: $TargetRef ($($targetSha.Substring(0, 8))) contains $baselineRef ($($baseSha.Substring(0, 8)))."
}

# ---------------------------------------------------------------------------
# Main Pipeline
# ---------------------------------------------------------------------------
if (-not $PSBoundParameters.ContainsKey("RcNum")) {
    $rawRcNum = if ($null -ne $env:BOTFLOW_RC_NUM) { $env:BOTFLOW_RC_NUM.Trim() } else { "" }
    if (-not [string]::IsNullOrWhiteSpace($rawRcNum)) {
        $parsedRc = 0
        if (-not [int]::TryParse($rawRcNum, [ref]$parsedRc) -or $parsedRc -lt 1) {
            Fail-Build "[DAO-148] invalid BOTFLOW_RC_NUM='$rawRcNum'; must be integer >= 1."
        }
        $RcNum = $parsedRc
    }
}
$py = Resolve-PythonCommand
$versionLabelTool = Join-Path $RepoRoot "packaging\common\version_label.py"
if (-not (Test-Path -LiteralPath $versionLabelTool -PathType Leaf)) {
    Fail-Build "[DAO-148] missing version SSOT resolver: $versionLabelTool"
}
$vlArgs = @($versionLabelTool, "--repo", $RepoRoot, "--check-no-semver-bump", "--format", "json", "--rc-num", "$RcNum")
if (-not [string]::IsNullOrWhiteSpace($Version)) { $vlArgs += @("--base-version-arg", $Version) }
if (-not [string]::IsNullOrWhiteSpace($PackageLabel)) { $vlArgs += @("--label", $PackageLabel) }
if (-not [string]::IsNullOrWhiteSpace($BranchRef)) { $vlArgs += @("--ref", $BranchRef) }
if (-not [string]::IsNullOrWhiteSpace($Mode)) { $vlArgs += @("--mode", $Mode) }
if ($ShortSha) { $vlArgs += "--short-sha" }
$vlRaw = (& $py @vlArgs) -join "`n"
if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($vlRaw)) {
    Fail-Build "[DAO-148] version_label.py validation failed."
}
$vlObj = $vlRaw | ConvertFrom-Json
$Version = [string]$vlObj.base_version
$PackageLabel = [string]$vlObj.package_label
$script:BranchTier = [string]$vlObj.branch_tier
$script:ResolvedBranchRef = [string]$vlObj.branch_ref
Write-Step "DAO-148 version resolved: tier=$($script:BranchTier) branch=$($script:ResolvedBranchRef) base=$Version package_label=$PackageLabel mode=$($vlObj.mode)"

Test-FreshBaseline -TargetRef "HEAD"
$gitHeadSha = (& git -C $RepoRoot rev-parse HEAD 2>$null)
if ($LASTEXITCODE -ne 0) { $gitHeadSha = "" } else { $gitHeadSha = $gitHeadSha.Trim() }
if (-not [string]::IsNullOrWhiteSpace($FingerprintCacheDir)) {
    $fpScript = Join-Path $RepoRoot "tools\layer_fingerprint.py"
    if (Test-Path -LiteralPath $fpScript -PathType Leaf) {
        $FingerprintCacheDir = Resolve-AbsPath -RawPath $FingerprintCacheDir
        & $py $fpScript --repo $RepoRoot --os windows --arch x64 --cache-dir $FingerprintCacheDir --write-manifest | Out-Null
        if ($LASTEXITCODE -ne 0) { Fail-Build "BF-709 layer_fingerprint.py failed." }
    }
}

if (-not $StageOnly -and -not $SkipBuild) {
    Invoke-NativeBuilds -PythonCmd $py
} else {
    Write-Step "Skipping compilation (-StageOnly / -SkipBuild active); validating staging dir '$StagingDir'."
}

if (-not (Test-Path -LiteralPath $StagingDir)) {
    Fail-Build "Staging directory does not exist: $StagingDir"
}

# Verify zero MinGW DLL leakage & PE-x64 headers on core binaries
$swVerify = [System.Diagnostics.Stopwatch]::StartNew()
Test-NoForbiddenMingwDlls -ExePath (Join-Path $StagingDir "resources\bin\botflow-core.exe")
Test-NoForbiddenMingwDlls -ExePath (Join-Path $StagingDir "resources\bin\botflow-cli.exe")
Test-NoForbiddenMingwDlls -ExePath (Join-Path $StagingDir "resources\bin\cua-driver.exe")
Test-NoForbiddenMingwDlls -ExePath (Join-Path $StagingDir "resources\bin\afar-host.exe")
$stagedViewerExe = Join-Path $StagingDir "resources\bin\afar-viewer.exe"
if (Test-Path -LiteralPath $stagedViewerExe -PathType Leaf) {
    Test-NoForbiddenMingwDlls -ExePath $stagedViewerExe
    Test-AfarViewerNoBannedDlls -ExePath $stagedViewerExe
}
Test-GuiSubsystemNoConsole -GuiExePath (Join-Path $StagingDir "BotFlow.exe")
if (-not $StageOnly) {
    Test-BotFlowPeIcon -GuiExePath (Join-Path $StagingDir "BotFlow.exe") -IcoPath $IconSrc -StageLabel "Stage-1"
    Test-BotFlowPeVersion -GuiExePath (Join-Path $StagingDir "BotFlow.exe") -ExpectedVersion $Version -StageLabel "Stage-1"
    Test-AppAsarContent -AsarPath (Join-Path $StagingDir "resources\app.asar") -PythonCmd $py -ExpectedVersion $Version
}

# Generate Stage-1 release-manifest.json
New-ReleaseManifest
$swVerify.Stop()

# Prepare Stage-2 artifact (NSIS installer unpacked by 7z; zip fallback only when explicitly requested)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$zipArtifact = Join-Path $OutDir "BotFlow-$PackageLabel-win-x64.zip"
$installerExe = Join-Path $OutDir "BotFlow-Setup-$PackageLabel-x64.exe"
$unpackedDir = Join-Path $OutDir "_nsis_verify_unpack"
$stage2Target = ""

if (-not $StageOnly) {
    $nsisExe = Resolve-NsisCommand
    $nsisArgs = @(
        "/INPUTCHARSET", "UTF8",
        "/DAPP_VERSION=$Version",
        "/DSTAGING_DIR=$StagingDir",
        "/DOUT_FILE=$installerExe",
        "/DAPP_ICON=$IconSrc"
    )
    if ($EffectiveFastPack) {
        $nsisArgs += "/DFAST_PACK=1"
        Write-Step "Fast pack active (/DFAST_PACK=1 -> zlib compressor)."
    }
    Write-Step "Building NSIS installer ($nsisExe): $installerExe"
    $swNsis = [System.Diagnostics.Stopwatch]::StartNew()
    & $nsisExe @nsisArgs $NsisScript
    $swNsis.Stop()
    $script:SecNsis = $swNsis.Elapsed.TotalSeconds
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $installerExe)) {
        Fail-Build "NSIS installer compilation failed."
    }

    # P0-2: Stage-2 verification MUST unpack the real NSIS .exe via 7z; fail hard if 7z is unavailable
    # unless the caller explicitly opts in to -AllowZipStage2Fallback.
    $swVerify.Start()
    $sevenZipExe = Resolve-SevenZipCommand
    if ($null -ne $sevenZipExe) {
        if (Test-Path -LiteralPath $unpackedDir) { Remove-Item -LiteralPath $unpackedDir -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $unpackedDir | Out-Null
        & $sevenZipExe x "-o$unpackedDir" -y $installerExe | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Remove-Item -LiteralPath $installerExe -Force -ErrorAction SilentlyContinue
            Fail-Build "7z failed to extract NSIS installer '$installerExe' for BF-ARCH-14 Stage-2 verification."
        }
        $stage2BotflowExe = Join-Path $unpackedDir "BotFlow.exe"
        Test-BotFlowPeIcon -GuiExePath $stage2BotflowExe -IcoPath $IconSrc -StageLabel "Stage-2 (NSIS 7z-unpacked)" -CleanupOnFail @($installerExe, $unpackedDir)
        Test-BotFlowPeVersion -GuiExePath $stage2BotflowExe -ExpectedVersion $Version -StageLabel "Stage-2 (NSIS 7z-unpacked)" -CleanupOnFail @($installerExe, $unpackedDir)
        $stage2Target = $unpackedDir
    } elseif ($AllowZipStage2Fallback) {
        Write-Warn "7z not found; -AllowZipStage2Fallback active — falling back to zip archive Stage-2 check (NSIS .exe payload itself was NOT unpacked)."
        $stage2Target = $zipArtifact
    } else {
        Remove-Item -LiteralPath $installerExe -Force -ErrorAction SilentlyContinue
        Fail-Build "7z not found in PATH to unpack and verify NSIS installer '$installerExe' (BF-261 Stage-2). Install 7-Zip or explicitly pass -AllowZipStage2Fallback."
    }
} else {
    $swVerify.Start()
    $stage2Target = $zipArtifact
}

if ($stage2Target -eq $zipArtifact) {
    if (Test-Path -LiteralPath $zipArtifact) { Remove-Item -LiteralPath $zipArtifact -Force }
    Write-Step "Creating Stage-2 verification archive: $zipArtifact"
    & $py -c "import sys, zipfile; from pathlib import Path; s=Path(sys.argv[1]); z=zipfile.ZipFile(sys.argv[2],'w',zipfile.ZIP_DEFLATED); [z.write(p, p.relative_to(s).as_posix()) for p in sorted(s.rglob('*')) if p.is_file()]; z.close()" $StagingDir $zipArtifact
    if ($LASTEXITCODE -ne 0) { Fail-Build "Failed to create Stage-2 archive." }
}

Write-Step "Running BF-ARCH-14 dual-stage packaging gate (--check-packaging win)..."
& $py $CheckArch --root $RepoRoot --check-packaging win --staging-dir $StagingDir --artifact $stage2Target
if ($LASTEXITCODE -ne 0) {
    if (Test-Path -LiteralPath $installerExe) { Remove-Item -LiteralPath $installerExe -Force -ErrorAction SilentlyContinue }
    if (Test-Path -LiteralPath $zipArtifact) { Remove-Item -LiteralPath $zipArtifact -Force -ErrorAction SilentlyContinue }
    if (Test-Path -LiteralPath $unpackedDir) { Remove-Item -LiteralPath $unpackedDir -Recurse -Force -ErrorAction SilentlyContinue }
    Fail-Build "BF-ARCH-14 packaging verification FAILED; removed broken Windows artifacts."
}

if (Test-Path -LiteralPath $unpackedDir) {
    Remove-Item -LiteralPath $unpackedDir -Recurse -Force -ErrorAction SilentlyContinue
}
$cachedElectronDir = Join-Path $OutDir "_electron_cache_dist"
if (Test-Path -LiteralPath $cachedElectronDir) {
    Remove-Item -LiteralPath $cachedElectronDir -Recurse -Force -ErrorAction SilentlyContinue
}

$gate4pScript = Join-Path $RepoRoot "tools\gate_fast_4piece.py"
if (-not $StageOnly -and (Test-Path -LiteralPath $gate4pScript -PathType Leaf)) {
    Write-Step "Running BF-710 post-stage gate (BOM-free manifest + expected-sha + PE RT_ICON)..."
    & $py $gate4pScript --repo $RepoRoot --mode post-stage --artifact-dir $StagingDir --expected-sha $gitHeadSha --os win
    if ($LASTEXITCODE -ne 0) {
        Fail-Build "BF-710 post-stage gate FAILED."
    }
}
$swVerify.Stop()
$script:SecVerify = $swVerify.Elapsed.TotalSeconds
$script:SwTotal.Stop()
Write-Host ("[build_win][TIMING] core={0:F1}s ui={1:F1}s nsis={2:F1}s verify={3:F1}s total={4:F1}s" -f `
    $script:SecCore, $script:SecUi, $script:SecNsis, $script:SecVerify, $script:SwTotal.Elapsed.TotalSeconds) -ForegroundColor Cyan

Write-Host "[build_win] Windows x64 package verified PASS." -ForegroundColor Green
exit 0
