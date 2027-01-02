; Dinero Windows installer (NSIS)
;
; One-click installer that bundles the Qt6 GUI, all daemon binaries,
; and the Qt runtime DLLs into C:\Program Files\Dinero\.
;
; Build with:
;   makensis /DVERSION=8.0.0-rc2 dinero-installer.nsi
;
; Layout in installer-stage/:
;   dinero-qt.exe             main GUI
;   dinerod.exe ... etc       daemon binaries
;   Qt6Core.dll, Qt6Gui.dll, Qt6Widgets.dll, Qt6Network.dll, ...
;   platforms/qwindows.dll    Qt platform plugin (required at runtime)
;   imageformats/, styles/, tls/, networkinformation/
;   LICENSE

!ifndef VERSION
  !define VERSION "0.0.0-dev"
!endif

!ifndef VERSION_NUMERIC
  !define VERSION_NUMERIC "0.0.0.0"
!endif

!define APP_NAME       "Dinero"
!define APP_VERSION    "${VERSION}"
!define APP_PUBLISHER  "DineroLabs"
!define APP_URL        "https://github.com/DineroLabs/dinero-v8"
!define APP_EXE        "dinero-qt.exe"
!define APP_REGKEY     "Software\${APP_NAME}"
!define APP_UNINSTKEY  "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APP_NAME}"

; Compress each file separately so the uncompressed recovery snapshots
; do not share a single NSIS stream exceeding the 2 GiB offset limit.
SetCompressor lzma
SetCompressorDictSize 64

Name "${APP_NAME}"
OutFile "dist\Dinero-${APP_VERSION}-windows-x86_64-Setup.exe"
; An explicit /D= from deployment tooling takes precedence. For interactive
; setup .onInit finds the installed copy before falling back to Program Files.
InstallDir ""
RequestExecutionLevel admin
Unicode true

; Embedded file metadata — shows up in:
;   - right-click installer.exe -> Properties -> Details ("Company: DineroLabs")
;   - Process Explorer / Task Manager publisher column
;   - shdocvw / Get-Item PowerShell metadata
; Note: this does NOT change the UAC dialog's "Verified publisher" /
; "Unknown publisher" line. That line is gated by Authenticode code
; signing (signtool + a code-signing certificate from a CA). Without
; signing, UAC always shows "Unknown publisher" no matter what
; metadata is embedded.
;
; VIProductVersion requires X.Y.Z.W numeric format (no -rc suffix).
VIProductVersion "${VERSION_NUMERIC}"
VIFileVersion    "${VERSION_NUMERIC}"
VIAddVersionKey "ProductName"      "${APP_NAME}"
VIAddVersionKey "CompanyName"      "${APP_PUBLISHER}"
VIAddVersionKey "LegalCopyright"   "Copyright (C) 2026 ${APP_PUBLISHER}"
VIAddVersionKey "FileDescription"  "${APP_NAME} Installer"
VIAddVersionKey "FileVersion"      "${APP_VERSION}"
VIAddVersionKey "ProductVersion"   "${APP_VERSION}"
VIAddVersionKey "InternalName"     "Dinero-Setup"
VIAddVersionKey "OriginalFilename" "Dinero-${APP_VERSION}-windows-x86_64-Setup.exe"

!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"
!insertmacro GetSize

Function .onInit
  ${If} $INSTDIR == ""
    ; Existing builds write InstallDir using the 64-bit registry view.
    SetRegView 64
    ReadRegStr $0 HKLM "${APP_REGKEY}" "InstallDir"
    ${If} $0 == ""
      SetRegView 32
      ReadRegStr $0 HKLM "${APP_REGKEY}" "InstallDir"
      SetRegView 64
    ${EndIf}
    ${If} $0 != ""
    ${AndIf} ${FileExists} "$0\${APP_EXE}"
      StrCpy $INSTDIR "$0"
    ${Else}
      StrCpy $INSTDIR "$PROGRAMFILES64\${APP_NAME}"
    ${EndIf}
  ${EndIf}
FunctionEnd

; Ensure the Microsoft Visual C++ 2015-2022 x64 Redistributable is present.
; Qt6Core.dll and dinero-qt.exe depend on VCRUNTIME140/MSVCP140; on a clean
; machine without the redistributable they fail to load with a "Qt6Core.dll"
; error when the user first opens the wallet.
; Mirrors dinero-server-installer.nsi.
Function IsVCRedistInstalled
  StrCpy $R0 "0"
  SetRegView 64
  ClearErrors
  ReadRegDWORD $0 HKLM "SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64" "Installed"
  ${IfNot} ${Errors}
  ${AndIf} $0 = 1
    StrCpy $R0 "1"
  ${EndIf}
FunctionEnd

Function EnsureVCRedist
  ; Always run the bundled (current) redistributable rather than skipping
  ; when *some* VC++ runtime is already present. A machine carrying an OLDER
  ; redist would pass a presence-only check yet still fail to load Qt 6.9's
  ; Qt6Core.dll. vc_redist is idempotent: exit 1638 ("newer already
  ; installed") and 3010 ("reboot required") are both success, so re-running
  ; on an already-current machine is a fast no-op.
  IfFileExists "$INSTDIR\vc_redist.x64.exe" 0 no_bundled_redist
    DetailPrint "Installing/updating Microsoft Visual C++ 2015-2022 x64 Redistributable..."
    ExecWait '"$INSTDIR\vc_redist.x64.exe" /install /quiet /norestart' $0
    ${If} $0 = 0
    ${OrIf} $0 = 3010
    ${OrIf} $0 = 1638
      DetailPrint "Microsoft Visual C++ runtime installer completed with exit code $0."
      Return
    ${EndIf}

    MessageBox MB_ICONSTOP "Microsoft Visual C++ 2015-2022 x64 Redistributable installation failed with exit code $0. Dinero cannot start without the MSVC runtime."
    Abort

  no_bundled_redist:
    ; No bundled installer in this package: fall back to a presence check.
    Call IsVCRedistInstalled
    ${If} $R0 = "1"
      DetailPrint "Microsoft Visual C++ runtime already installed."
      Return
    ${EndIf}
    MessageBox MB_ICONSTOP "Microsoft Visual C++ 2015-2022 x64 Redistributable is not installed, and vc_redist.x64.exe was not bundled in this installer. Install the official x64 redistributable from Microsoft, then rerun this installer."
    Abort
FunctionEnd

; Wait for Qt to close its node. A node may be checkpointing a wallet or
; finishing recovery. Never force it down to replace a locked binary.
Function CloseRunningDinero
  DetailPrint "Closing Dinero and waiting for wallet changes to finish..."
  nsExec::Exec '"$SYSDIR\taskkill.exe" /IM dinero-qt.exe'
  Pop $0
  StrCpy $1 120
  wait_for_shutdown:
    ; OPEN_EXISTING with no sharing. Probe the installed binaries without
    ; writing to them. A separate server in another folder stays running.
    ${If} ${FileExists} "$INSTDIR\${APP_EXE}"
      System::Call 'kernel32::CreateFileW(w "$INSTDIR\${APP_EXE}", i 0x40000000, i 0, p 0, i 3, i 128, p 0) p .r0'
      ${If} $0 == -1
        Goto still_running
      ${EndIf}
      System::Call 'kernel32::CloseHandle(p r0)'
    ${EndIf}
    ${If} ${FileExists} "$INSTDIR\dinerod.exe"
      System::Call 'kernel32::CreateFileW(w "$INSTDIR\dinerod.exe", i 0x40000000, i 0, p 0, i 3, i 128, p 0) p .r0'
      ${If} $0 == -1
        Goto still_running
      ${EndIf}
      System::Call 'kernel32::CloseHandle(p r0)'
    ${EndIf}
    Goto wallet_closed
  still_running:
    Sleep 1000
    IntOp $1 $1 - 1
    ${If} $1 > 0
      Goto wait_for_shutdown
    ${EndIf}
    MessageBox MB_OK|MB_ICONSTOP "Dinero is still in use. Close Dinero, wait for it to finish saving your wallets, then run Setup again." /SD IDOK
    SetErrorLevel 1
    Abort
  wallet_closed:
  nsExec::Exec 'taskkill /F /IM dinero-gpu-miner.exe'
  Pop $0
  nsExec::Exec 'taskkill /F /IM dinero-miner.exe'
  Pop $0
  nsExec::Exec 'taskkill /F /IM dinero-stratum-worker.exe'
  Pop $0
  nsExec::Exec 'taskkill /F /IM dinero-solo-miner.exe'
  Pop $0
  nsExec::Exec 'taskkill /F /IM dinero-sv2-miner.exe'
  Pop $0
  nsExec::Exec 'taskkill /F /IM dinero-sv2-gpu-miner.exe'
  Pop $0
  Sleep 1000
FunctionEnd

!define MUI_ABORTWARNING

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "..\..\LICENSE"
!insertmacro MUI_PAGE_INSTFILES
; An elevated installer may run under a different Windows account. A wallet
; launched from here would then look in that administrator's AppData.
!define MUI_FINISHPAGE_TEXT "Open Dinero from the Start menu or desktop in your usual Windows account. Dinero will check for existing wallets automatically."
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_WELCOME
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_UNPAGE_FINISH

!insertmacro MUI_LANGUAGE "English"

Section "Dinero (required)" SecCore
  SectionIn RO

  ; All-users install: write to HKLM + the system-wide Start Menu so
  ; every user on the box sees the shortcut + Add/Remove entry. Without
  ; this, NSIS defaults to the elevating user's per-user context
  ; (HKCU + $APPDATA\Microsoft\Windows\Start Menu) which is wrong for
  ; an installer that already requested admin via RequestExecutionLevel.
  SetShellVarContext all

  ; 64-bit registry view: NSIS itself runs as a 32-bit process so
  ; HKLM writes are redirected to HKLM\Software\WOW6432Node\... by
  ; default. Our payload is 64-bit (dinerod/dinero-qt are x86_64),
  ; so the Add/Remove entry belongs in the 64-bit hive where 64-bit
  ; readers expect it. Add/Remove Programs reads both views and
  ; aggregates, but only the 64-bit hive is the canonical home.
  SetRegView 64

  ; Close any running Dinero so the overwrite below can't fail on a locked
  ; Qt6Core.dll / dinerod.exe (the "file in use" Retry prompt on upgrade).
  Call CloseRunningDinero

  SetOutPath "$INSTDIR"
  File /r "dist\installer-stage\*.*"

  ; Install the MSVC runtime before any launch, or Qt6Core.dll won't load
  ; on a clean machine. vc_redist.x64.exe is bundled into $INSTDIR above.
  Call EnsureVCRedist

  ; Start Menu
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\Uninstall ${APP_NAME}.lnk" "$INSTDIR\Uninstall.exe"

  ; Registry: own key + Add/Remove Programs entry
  WriteRegStr HKLM "${APP_REGKEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "${APP_REGKEY}" "Version"    "${APP_VERSION}"

  WriteRegStr   HKLM "${APP_UNINSTKEY}" "DisplayName"     "${APP_NAME}"
  WriteRegStr   HKLM "${APP_UNINSTKEY}" "DisplayVersion"  "${APP_VERSION}"
  WriteRegStr   HKLM "${APP_UNINSTKEY}" "DisplayIcon"     "$INSTDIR\${APP_EXE}"
  WriteRegStr   HKLM "${APP_UNINSTKEY}" "Publisher"       "${APP_PUBLISHER}"
  WriteRegStr   HKLM "${APP_UNINSTKEY}" "URLInfoAbout"    "${APP_URL}"
  WriteRegStr   HKLM "${APP_UNINSTKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr   HKLM "${APP_UNINSTKEY}" "UninstallString" "$INSTDIR\Uninstall.exe"
  WriteRegStr   HKLM "${APP_UNINSTKEY}" "QuietUninstallString" "$\"$INSTDIR\Uninstall.exe$\" /S"
  WriteRegDWORD HKLM "${APP_UNINSTKEY}" "NoModify" 1
  WriteRegDWORD HKLM "${APP_UNINSTKEY}" "NoRepair" 1

  ; Estimated install size, for Add/Remove Programs display
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKLM "${APP_UNINSTKEY}" "EstimatedSize" "$0"

  WriteUninstaller "$INSTDIR\Uninstall.exe"
SectionEnd

Section "Desktop shortcut" SecDesktop
  SetShellVarContext all
  CreateShortcut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0
SectionEnd

; ====================================================================
; Uninstall section
; ====================================================================
;
; Removes:
;   - $INSTDIR (the program files we installed)
;   - Start Menu group
;   - Desktop shortcut (if it exists)
;   - Registry keys (own + Add/Remove)
;
; Preserves:
;   - %APPDATA%\Dinero (wallet datadir) — never touched by uninstall
;     so users don't lose their wallets when reinstalling/upgrading.

Section "Uninstall"
  ; Match the install-side context so HKLM/All Users paths are used.
  SetShellVarContext all
  SetRegView 64

  Delete "$INSTDIR\Uninstall.exe"

  ; windeployqt drops a half-dozen Qt plugin subdirs (platforms,
  ; imageformats, styles, tls, networkinformation, iconengines,
  ; generic, plus possibly more depending on Qt version). Rather
  ; than enumerate them all and risk leaving one behind, blow the
  ; whole InstallDir away. Standard pattern used by Bitcoin Core
  ; and every Windows app installer.
  ;
  ; Safety: $INSTDIR is set by the install registry write at install
  ; time and read back during setup, so it points only at our
  ; own dedicated dir. We never installed to a shared path.
  RMDir /r "$INSTDIR"

  ; Start Menu
  Delete "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\Uninstall ${APP_NAME}.lnk"
  RMDir "$SMPROGRAMS\${APP_NAME}"

  ; Desktop (may not exist if the user unchecked the option)
  Delete "$DESKTOP\${APP_NAME}.lnk"

  ; Registry
  DeleteRegKey HKLM "${APP_REGKEY}"
  DeleteRegKey HKLM "${APP_UNINSTKEY}"

  ; NOTE: We intentionally do NOT remove %APPDATA%\${APP_NAME} —
  ; the wallet datadir survives uninstall so users can reinstall or
  ; upgrade without losing wallets.
SectionEnd
