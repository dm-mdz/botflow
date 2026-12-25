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
    [string]$Version = "3.0.0",
    [string]$StagingDir = "",
    [string]$OutDir = "",
    [string]$CoreBuildDir = "",
    [string]$ElectronDistDir = "",
    [string]$FingerprintCacheDir = "",
    [switch]$StageOnly,
    [switch]$SkipBuild,
    [switch]$SkipCoreBuild,
    [switch]$AllowZipStage2Fallback,
    [string]$NsisBin = "makensis.exe",
    [string]$PythonBin = "python"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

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

public static class BotFlowPeIconTool
{
    private const uint LOAD_LIBRARY_AS_DATAFILE = 0x00000002;
    private static readonly IntPtr RT_ICON = new IntPtr(3);
    private static readonly IntPtr RT_GROUP_ICON = new IntPtr(14);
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
            foreach (ResId g in oldGroups)
            {
                IntPtr p = g.IsInt ? new IntPtr(g.IntId) : Marshal.StringToHGlobalUni(g.StrName);
                try
                {
                    if (!DeleteResourceW(hUpd, RT_GROUP_ICON, p, g.Lang, IntPtr.Zero, 0))
                    {
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "DeleteResourceW failed for RT_GROUP_ICON");
                    }
                }
                finally
                {
                    if (!g.IsInt && p != IntPtr.Zero) Marshal.FreeHGlobal(p);
                }
            }
            foreach (ResId ic in oldIcons)
            {
                IntPtr p = ic.IsInt ? new IntPtr(ic.IntId) : Marshal.StringToHGlobalUni(ic.StrName);
                try
                {
                    if (!DeleteResourceW(hUpd, RT_ICON, p, ic.Lang, IntPtr.Zero, 0))
                    {
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "DeleteResourceW failed for RT_ICON");
                    }
                }
                finally
                {
                    if (!ic.IsInt && p != IntPtr.Zero) Marshal.FreeHGlobal(p);
                }
            }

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
}
'@
    Add-Type -TypeDefinition $csharp -Language CSharp -ErrorAction Stop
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
        $staticLinkerFlags = "-static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic"
        $cmakeGenArgs = @()
        if (Get-Command "ninja" -ErrorAction SilentlyContinue) {
            $cmakeGenArgs = @("-G", "Ninja")
        }
        $launcherArgs = @()
        if (Get-Command "sccache" -ErrorAction SilentlyContinue) {
            $launcherArgs = @("-DCMAKE_C_COMPILER_LAUNCHER=sccache")
        } elseif (Get-Command "ccache" -ErrorAction SilentlyContinue) {
            $launcherArgs = @("-DCMAKE_C_COMPILER_LAUNCHER=ccache")
        }
        & cmake -S $RepoRoot -B $CoreBuildDir @cmakeGenArgs @launcherArgs -DCMAKE_BUILD_TYPE=Release `
            "-DCMAKE_EXE_LINKER_FLAGS=$staticLinkerFlags"
        if ($LASTEXITCODE -ne 0) { Fail-Build "CMake configure failed." }
        & cmake --build $CoreBuildDir --config Release --parallel 4 --target botflow-core botflow-cli
        if ($LASTEXITCODE -ne 0) { Fail-Build "CMake build failed." }
    }

    # 2. Prepare clean staging tree & copy Electron runtime as BotFlow.exe
    $uiDir = Join-Path $RepoRoot "clients\desktop\ui"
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

    # Embed official product icon into BotFlow.exe PE RT_GROUP_ICON(14)/RT_ICON(3) resources (P0 A04)
    Set-BotFlowPeIcon -GuiExePath $botflowExe -IcoPath $IconSrc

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

    $gitHeadSha = (& git -C $RepoRoot rev-parse HEAD 2>$null)
    if ($LASTEXITCODE -ne 0) { $gitHeadSha = "" } else { $gitHeadSha = $gitHeadSha.Trim() }
    $manifestObj = [ordered]@{
        platform     = [string]$spec.platform
        version      = $Version
        git_sha      = $gitHeadSha
        generated_at = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ")
        files        = $filesMap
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
Test-FreshBaseline -TargetRef "HEAD"
$py = Resolve-PythonCommand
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
Test-NoForbiddenMingwDlls -ExePath (Join-Path $StagingDir "resources\bin\botflow-core.exe")
Test-NoForbiddenMingwDlls -ExePath (Join-Path $StagingDir "resources\bin\botflow-cli.exe")
Test-GuiSubsystemNoConsole -GuiExePath (Join-Path $StagingDir "BotFlow.exe")
if (-not $StageOnly) {
    Test-BotFlowPeIcon -GuiExePath (Join-Path $StagingDir "BotFlow.exe") -IcoPath $IconSrc -StageLabel "Stage-1"
    Test-AppAsarContent -AsarPath (Join-Path $StagingDir "resources\app.asar") -PythonCmd $py -ExpectedVersion $Version
}

# Generate Stage-1 release-manifest.json
New-ReleaseManifest

# Prepare Stage-2 artifact (NSIS installer unpacked by 7z; zip fallback only when explicitly requested)
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$zipArtifact = Join-Path $OutDir "BotFlow-$Version-win-x64.zip"
$installerExe = Join-Path $OutDir "BotFlow-Setup-$Version-x64.exe"
$unpackedDir = Join-Path $OutDir "_nsis_verify_unpack"
$stage2Target = ""

if (-not $StageOnly) {
    $nsisExe = Resolve-NsisCommand
    Write-Step "Building NSIS installer ($nsisExe): $installerExe"
    & $nsisExe "/INPUTCHARSET" "UTF8" "/DAPP_VERSION=$Version" "/DSTAGING_DIR=$StagingDir" "/DOUT_FILE=$installerExe" "/DAPP_ICON=$IconSrc" $NsisScript
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $installerExe)) {
        Fail-Build "NSIS installer compilation failed."
    }

    # P0-2: Stage-2 verification MUST unpack the real NSIS .exe via 7z; fail hard if 7z is unavailable
    # unless the caller explicitly opts in to -AllowZipStage2Fallback.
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
        $stage2Target = $unpackedDir
    } elseif ($AllowZipStage2Fallback) {
        Write-Warn "7z not found; -AllowZipStage2Fallback active — falling back to zip archive Stage-2 check (NSIS .exe payload itself was NOT unpacked)."
        $stage2Target = $zipArtifact
    } else {
        Remove-Item -LiteralPath $installerExe -Force -ErrorAction SilentlyContinue
        Fail-Build "7z not found in PATH to unpack and verify NSIS installer '$installerExe' (BF-261 Stage-2). Install 7-Zip or explicitly pass -AllowZipStage2Fallback."
    }
} else {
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

Write-Host "[build_win] Windows x64 package verified PASS." -ForegroundColor Green
exit 0
