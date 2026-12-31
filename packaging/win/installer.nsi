; BotFlow Phase 3 Windows x64 Clean Installer (NSIS 3.x)
; - Clean install: desktop shortcut unchecked by default (/o)
; - Supports silent installation (/S) and custom target (/D=...)
; - Clean uninstall: terminates running processes, removes installed files,
;   shortcuts, and all installer registry keys without leaving registry debris.

!include "MUI2.nsh"
!include "x64.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"

!ifndef APP_VERSION
  !define APP_VERSION "3.1.0"
!endif
!ifndef STAGING_DIR
  !define STAGING_DIR "staging"
!endif
!ifndef OUT_FILE
  !define OUT_FILE "dist\BotFlow-Setup-${APP_VERSION}-x64.exe"
!endif
!ifndef APP_ICON
  !define APP_ICON "${__FILEDIR__}\botflow.ico"
!endif

!define APP_NAME "BotFlow"
!define APP_PUBLISHER "BotFlow"
!define APP_EXE "BotFlow.exe"
!define UNINSTALL_REG_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APP_NAME}"
!define APP_REG_KEY "Software\${APP_NAME}"

Unicode True
Name "${APP_NAME} ${APP_VERSION}"
OutFile "${OUT_FILE}"
InstallDir "$LOCALAPPDATA\Programs\${APP_NAME}"
InstallDirRegKey HKCU "${APP_REG_KEY}" "InstallDir"
RequestExecutionLevel user
!ifdef FAST_PACK
  SetCompressor zlib
!else
  SetCompressor /SOLID lzma
!endif
ShowInstDetails show
ShowUninstDetails show

; Modern UI configuration
!define MUI_ICON "${APP_ICON}"
!define MUI_UNICON "${APP_ICON}"
!define MUI_ABORTWARNING
!define MUI_COMPONENTSPAGE_NODESC
!define MUI_FINISHPAGE_NOAUTOCLOSE
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_EXE}"
!define MUI_FINISHPAGE_RUN_NOTCHECKED

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_UNPAGE_FINISH

!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "English"

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_OK|MB_ICONSTOP "BotFlow 仅支持 64 位 Windows (x64) 系统。" /SD IDOK
    Abort
  ${EndIf}
  SetRegView 64
FunctionEnd

Function un.onInit
  SetRegView 64
FunctionEnd

!macro StopTargetProcesses
  ; Targeted close: ONLY stop BotFlow.exe / botflow-core.exe / afar-host.exe running from $INSTDIR (BF-823 GAP-07).
  ; Passes $INSTDIR via environment variable to avoid quoting/escaping hazards.
  ; Attempts graceful CloseMainWindow() first, waits briefly, then terminates ONLY matched PIDs.
  System::Call 'Kernel32::SetEnvironmentVariable(t "BOTFLOW_TARGET_DIR", t "$INSTDIR")'
  nsExec::ExecToLog `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -Command "$$d=$$env:BOTFLOW_TARGET_DIR;if(-not $$d){exit 0};$$d=[IO.Path]::GetFullPath($$d).TrimEnd('\')+'\';$$ps=@(Get-CimInstance Win32_Process -EA 0|?{($$_.Name -ieq '${APP_EXE}' -or $$_.Name -ieq 'botflow-core.exe' -or $$_.Name -ieq 'afar-host.exe') -and $$_.ExecutablePath -and $$_.ExecutablePath.StartsWith($$d,[StringComparison]::OrdinalIgnoreCase)});if(!$$ps){exit 0};$$s=$$false;foreach($$w in $$ps){if($$w.Name -ieq '${APP_EXE}'){$$p=Get-Process -Id $$w.ProcessId -EA 0;if($$p -and $$p.MainWindowHandle -ne 0 -and $$p.CloseMainWindow()){$$s=$$true}}};if($$s){for($$i=0;$$i -lt 15;$$i++){Start-Sleep -Milliseconds 150;if(-not($$ps|?{Get-Process -Id $$_.ProcessId -EA 0})){exit 0}}};$$ps|%{Stop-Process -Id $$_.ProcessId -Force -EA 0}"`
  System::Call 'Kernel32::SetEnvironmentVariable(t "BOTFLOW_TARGET_DIR", p 0)'
  Sleep 250
!macroend

!macro EnsureAfarHostFirewall
  ; BF-1146: Best-effort Windows Defender Firewall inbound UDP Allow rule for afar-host.exe.
  ; Passes $INSTDIR via env var to avoid quoting hazards; skips cleanly when non-elevated (HKCU user install).
  System::Call 'Kernel32::SetEnvironmentVariable(t "BOTFLOW_TARGET_DIR", t "$INSTDIR")'
  nsExec::ExecToLog `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -Command "$$d=$$env:BOTFLOW_TARGET_DIR;if(-not $$d){exit 0};$$isAdm=([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator);if(-not $$isAdm){exit 0};$$p=Join-Path $$d 'resources\bin\afar-host.exe';if(-not(Test-Path -LiteralPath $$p -PathType Leaf)){exit 0};$$n='BotFlow Afar Host Inbound UDP';Get-NetFirewallRule -DisplayName $$n -EA 0|Remove-NetFirewallRule -EA 0;New-NetFirewallRule -DisplayName $$n -Direction Inbound -Action Allow -Protocol UDP -Program $$p -Profile Any -Enabled True -Description 'Allow BotFlow afar-host.exe inbound UDP (BF-1146)'|Out-Null"`
  System::Call 'Kernel32::SetEnvironmentVariable(t "BOTFLOW_TARGET_DIR", p 0)'
!macroend

!macro RemoveAfarHostFirewall
  ; BF-1146: Remove afar-host.exe firewall rule on uninstall when running elevated (0 leftovers).
  nsExec::ExecToLog `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -Command "$$isAdm=([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator);if(-not $$isAdm){exit 0};Get-NetFirewallRule -DisplayName 'BotFlow Afar Host Inbound UDP' -EA 0|Remove-NetFirewallRule -EA 0"`
!macroend

; ---------------------------------------------------------------------------
; Required core installation section (read-only / always selected)
; ---------------------------------------------------------------------------
Section "BotFlow 核心程序（必选）" SecCore
  SectionIn RO

  ; Gracefully close only running instances installed under $INSTDIR before overwriting binaries
  !insertmacro StopTargetProcesses

  SetOutPath "$INSTDIR"
  File /r "${STAGING_DIR}\*.*"

  ; Best-effort inbound UDP Allow rule for afar-host.exe when elevated (BF-1146)
  !insertmacro EnsureAfarHostFirewall

  ; Start Menu shortcut
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\resources\icons\botflow.ico" 0
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\卸载 ${APP_NAME}.lnk" "$INSTDIR\Uninstall.exe"

  ; Write clean uninstaller and minimal uninstall registry metadata
  WriteUninstaller "$INSTDIR\Uninstall.exe"

  WriteRegStr HKCU "${APP_REG_KEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "${APP_REG_KEY}" "Version" "${APP_VERSION}"

  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayName" "${APP_NAME}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "Publisher" "${APP_PUBLISHER}"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "DisplayIcon" "$INSTDIR\resources\icons\botflow.ico"
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKCU "${UNINSTALL_REG_KEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKCU "${UNINSTALL_REG_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINSTALL_REG_KEY}" "NoRepair" 1

  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${UNINSTALL_REG_KEY}" "EstimatedSize" "$0"
SectionEnd

; ---------------------------------------------------------------------------
; Optional desktop shortcut — UNCHECKED by default (/o) for clean install
; ---------------------------------------------------------------------------
Section /o "创建桌面快捷方式" SecDesktop
  CreateShortcut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\resources\icons\botflow.ico" 0
SectionEnd

; ---------------------------------------------------------------------------
; Clean uninstaller — removes binaries, shortcuts, and all installer registry keys
; ---------------------------------------------------------------------------
Section "Uninstall"
  ; Stop only BotFlow processes running from $INSTDIR before file removal
  !insertmacro StopTargetProcesses

  ; Remove afar-host.exe firewall rule when elevated (BF-1146)
  !insertmacro RemoveAfarHostFirewall

  ; Remove shortcuts
  Delete "$DESKTOP\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\卸载 ${APP_NAME}.lnk"
  RMDir "$SMPROGRAMS\${APP_NAME}"

  ; Remove installed program directory (user workspace & database live outside $INSTDIR)
  Delete "$INSTDIR\Uninstall.exe"
  RMDir /r "$INSTDIR"

  ; Wipe all registry entries written by installer (zero registry leftovers)
  DeleteRegKey HKCU "${UNINSTALL_REG_KEY}"
  DeleteRegKey HKCU "${APP_REG_KEY}"
SectionEnd
