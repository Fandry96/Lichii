; SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
; SPDX-License-Identifier: GPL-3.0-or-later
;
; Per-user (zero-admin) Windows NSIS installer for Lichii.
;
; Usage:
;   makensis -DPRODUCT_VERSION=build-123 -DARCH=x86_64 -DVARIANT=standard \
;            [-DBINARY_SOURCE_DIR=..\build\release\bin] \
;            [-DMANIFEST_FILE=..\build\release\installer\install-manifest.txt] \
;            [-DOUT_FILE=..\build\release\installer\lichii-windows-x86_64-setup.exe] \
;            dist/installer.nsi

; Require these for makensis.
!ifndef PRODUCT_VERSION
  !error "PRODUCT_VERSION must be defined"
!endif

!ifndef ARCH
  !error "ARCH must be defined"
!endif

!ifndef VARIANT
  !error "VARIANT must be defined"
!endif

!ifndef BINARY_SOURCE_DIR
  !define BINARY_SOURCE_DIR "..\bin"
!endif

!ifndef MANIFEST_FILE
  !define MANIFEST_FILE "${BINARY_SOURCE_DIR}\install-manifest.txt"
!endif

!define PRODUCT_NAME "Lichii"
!define PRODUCT_PUBLISHER "Lichii contributors"
!define PRODUCT_WEB_SITE "https://github.com/zortos293/Lichii"
!define PRODUCT_PROGID "Lichii.File"
!define PRODUCT_DIR_REGKEY "Software\Microsoft\Windows\CurrentVersion\App Paths\lichii.exe"
!define PRODUCT_UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT_NAME}"

!ifndef OUT_FILE
  !define OUT_FILE "${PRODUCT_NAME}-Windows-${PRODUCT_VERSION}-${ARCH}-${VARIANT}-installer.exe"
!endif

Unicode true
ManifestDPIAware true
RequestExecutionLevel user

Name "${PRODUCT_NAME}"
OutFile "${OUT_FILE}"
SetCompressor /SOLID lzma
InstallDir "$LOCALAPPDATA\${PRODUCT_NAME}"
InstallDirRegKey HKCU "${PRODUCT_UNINST_KEY}" "InstallLocation"
ShowInstDetails show
ShowUnInstDetails show

!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "nsDialogs.nsh"
!include "FileFunc.nsh"

; MUI Settings
!define MUI_ICON "lichii.ico"
!define MUI_UNICON "${NSISDIR}\Contrib\Graphics\Icons\modern-uninstall.ico"
!define MUI_WELCOMEFINISHPAGE_BITMAP "installer_sidebar.bmp"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "installer_sidebar.bmp"
!define MUI_HEADERIMAGE
!define MUI_HEADERIMAGE_RIGHT
!define MUI_HEADERIMAGE_BITMAP "installer_header.bmp"
!define MUI_HEADERIMAGE_UNBITMAP "installer_header.bmp"

; Installer pages
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "..\LICENSE.txt"
Page custom optionsPageCreate optionsPageLeave
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN "$INSTDIR\lichii.exe"
!insertmacro MUI_PAGE_FINISH

; Uninstaller pages
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

; Variables
Var OptionsPageDialog
Var DesktopShortcutCheckbox
Var DesktopShortcut
Var FileAssocCheckbox
Var RegisterFileAssoc

; Language files (aligned with shipped dist/languages/*.ts)
!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "Arabic"
!insertmacro MUI_LANGUAGE "Catalan"
!insertmacro MUI_LANGUAGE "Czech"
!insertmacro MUI_LANGUAGE "Danish"
!insertmacro MUI_LANGUAGE "Dutch"
!insertmacro MUI_LANGUAGE "Finnish"
!insertmacro MUI_LANGUAGE "French"
!insertmacro MUI_LANGUAGE "German"
!insertmacro MUI_LANGUAGE "Greek"
!insertmacro MUI_LANGUAGE "Hungarian"
!insertmacro MUI_LANGUAGE "Indonesian"
!insertmacro MUI_LANGUAGE "Italian"
!insertmacro MUI_LANGUAGE "Japanese"
!insertmacro MUI_LANGUAGE "Korean"
!insertmacro MUI_LANGUAGE "Norwegian"
!insertmacro MUI_LANGUAGE "Polish"
!insertmacro MUI_LANGUAGE "Portuguese"
!insertmacro MUI_LANGUAGE "PortugueseBR"
!insertmacro MUI_LANGUAGE "Russian"
!insertmacro MUI_LANGUAGE "SimpChinese"
!insertmacro MUI_LANGUAGE "Spanish"
!insertmacro MUI_LANGUAGE "Swedish"
!insertmacro MUI_LANGUAGE "TradChinese"
!insertmacro MUI_LANGUAGE "Turkish"
!insertmacro MUI_LANGUAGE "Ukrainian"
!insertmacro MUI_LANGUAGE "Vietnamese"

; MUI end ------

; Verify that lichii.exe in $INSTDIR is not locked by a running instance.
!macro ENSURE_NOT_RUNNING UNPREFIX
Function ${UNPREFIX}EnsureNotRunning
  IfFileExists "$INSTDIR\lichii.exe" 0 done
    ClearErrors
    FileOpen $0 "$INSTDIR\lichii.exe" a
    ${If} ${Errors}
      MessageBox MB_OK|MB_ICONSTOP "Lichii appears to be running in $INSTDIR.$\r$\nPlease close Lichii and try again."
      Abort
    ${EndIf}
    FileClose $0
  done:
FunctionEnd
!macroend

!insertmacro ENSURE_NOT_RUNNING ""
!insertmacro ENSURE_NOT_RUNNING "un."

; Convert forward slashes to backslashes, validate a manifest relative path (rejecting
; absolute paths, drive prefixes, '..' segments, and protected 'user' paths), delete the file,
; and prune any now-empty parent directories up to $INSTDIR (non-recursively).
; Expects relative path on the stack.
Function un.RemoveManifestFile
  Exch $R0 ; relative path
  Push $R1 ; index / length
  Push $R2 ; normalized backslash path
  Push $R3 ; current char
  Push $R4 ; path segment / parent dir

  StrCpy $R2 ""
  StrCpy $R4 ""
  StrLen $R1 $R0
  ${If} $R1 == 0
    Goto cleanup_done
  ${EndIf}

  ; Normalize '/' -> '\' and validate segments as we walk.
  Push $R5 ; loop cursor
  StrCpy $R5 0
  ${DoWhile} $R5 < $R1
    StrCpy $R3 $R0 1 $R5
    ${If} $R3 == "/"
      StrCpy $R3 "\"
    ${EndIf}
    ; Reject drive letters or control characters.
    ${If} $R3 == ":"
      Pop $R5
      Goto cleanup_done
    ${EndIf}
    ${If} $R3 == "\"
      ; Reject leading slash, empty segment, or '..' traversal segment.
      ${If} $R4 == ""
      ${OrIf} $R4 == "."
      ${OrIf} $R4 == ".."
        Pop $R5
        Goto cleanup_done
      ${EndIf}
      ; Never touch the protected top-level portable user/ folder.
      ${If} $R2 == ""
      ${AndIf} $R4 == "user"
        Pop $R5
        Goto cleanup_done
      ${EndIf}
      ${If} $R2 == ""
        StrCpy $R2 "$R4"
      ${Else}
        StrCpy $R2 "$R2\$R4"
      ${EndIf}
      StrCpy $R4 ""
    ${Else}
      StrCpy $R4 "$R4$R3"
    ${EndIf}
    IntOp $R5 $R5 + 1
  ${Loop}
  Pop $R5

  ; Validate the final filename segment.
  ${If} $R4 == ""
  ${OrIf} $R4 == "."
  ${OrIf} $R4 == ".."
    Goto cleanup_done
  ${EndIf}
  ${If} $R2 == ""
    ${If} $R4 == "user"
      Goto cleanup_done
    ${EndIf}
    StrCpy $R2 "$R4"
  ${Else}
    StrCpy $R2 "$R2\$R4"
  ${EndIf}

  ; Delete the tracked file.
  Delete "$INSTDIR\$R2"

  ; Non-recursively prune empty parent directories up to $INSTDIR so folders introduced by
  ; either the installer or subsequent in-app updates are cleaned up without touching user data.
  StrCpy $R4 $R2
  ${Do}
    StrLen $R1 $R4
    ${If} $R1 == 0
      ${ExitDo}
    ${EndIf}
    IntOp $R1 $R1 - 1
    ${DoWhile} $R1 >= 0
      StrCpy $R3 $R4 1 $R1
      ${If} $R3 == "\"
        ${ExitDo}
      ${EndIf}
      IntOp $R1 $R1 - 1
    ${Loop}
    ${If} $R1 <= 0
      ${ExitDo}
    ${EndIf}
    StrCpy $R4 $R4 $R1
    RMDir "$INSTDIR\$R4"
  ${Loop}

  cleanup_done:
  Pop $R4
  Pop $R3
  Pop $R2
  Pop $R1
  Pop $R0
FunctionEnd

; Safely remove a per-user extension registration only when Lichii owns it.
!macro UNREGISTER_EXTENSION EXT
  DeleteRegValue HKCU "Software\Classes\${EXT}\OpenWithProgids" "${PRODUCT_PROGID}"
  ClearErrors
  ReadRegStr $0 HKCU "Software\Classes\${EXT}" ""
  ${If} $0 == "${PRODUCT_PROGID}"
  ${OrIf} $0 == "${PRODUCT_NAME}"
    DeleteRegValue HKCU "Software\Classes\${EXT}" ""
  ${EndIf}
  ; Remove the extension key only if it is now completely empty.
  DeleteRegKey /ifempty HKCU "Software\Classes\${EXT}\OpenWithProgids"
  DeleteRegKey /ifempty HKCU "Software\Classes\${EXT}"
!macroend

Function .onInit
  SetShellVarContext current
  StrCpy $DesktopShortcut 1
  StrCpy $RegisterFileAssoc 0

  !insertmacro MUI_LANGDLL_DISPLAY
FunctionEnd

Function un.onInit
  SetShellVarContext current
FunctionEnd

Function optionsPageCreate
  !insertmacro MUI_HEADER_TEXT "Install Options" "Choose shortcuts and file integration for the current user."
  nsDialogs::Create 1018
  Pop $OptionsPageDialog
  ${If} $OptionsPageDialog == error
    Abort
  ${EndIf}

  ${NSD_CreateCheckbox} 0u 0u 100% 12u "Create a desktop shortcut"
  Pop $DesktopShortcutCheckbox
  ${NSD_SetState} $DesktopShortcutCheckbox $DesktopShortcut

  ${NSD_CreateCheckbox} 0u 18u 100% 12u "Register Switch file associations (.nsp, .xci, .nro, .kip) for current user"
  Pop $FileAssocCheckbox
  ${NSD_SetState} $FileAssocCheckbox $RegisterFileAssoc

  nsDialogs::Show
FunctionEnd

Function optionsPageLeave
  ${NSD_GetState} $DesktopShortcutCheckbox $DesktopShortcut
  ${NSD_GetState} $FileAssocCheckbox $RegisterFileAssoc
FunctionEnd

Section "Base"
  SectionIn RO

  Call EnsureNotRunning

  ; Cleanly uninstall an existing installation in the same target folder before overwriting.
  ${If} ${FileExists} "$INSTDIR\uninst.exe"
    ClearErrors
    ExecWait '"$INSTDIR\uninst.exe" /S _?=$INSTDIR' $0
    ${If} ${Errors}
      MessageBox MB_OK|MB_ICONSTOP "Failed to launch the previous uninstaller in $INSTDIR.$\r$\nPlease uninstall the existing version manually and try again."
      Abort
    ${EndIf}
    ${If} $0 != 0
      MessageBox MB_OK|MB_ICONSTOP "The previous uninstaller failed with exit code $0.$\r$\nPlease close Lichii and try again."
      Abort
    ${EndIf}
  ${EndIf}

  SetOutPath "$INSTDIR"

  ; The binplaced build output will be included verbatim.
  File /r "${BINARY_SOURCE_DIR}\*"
  ; Ship install-manifest.txt in UpdateInstaller's shared newline-separated relative-path format.
  File "/oname=install-manifest.txt" "${MANIFEST_FILE}"

  ; Create Start Menu and optional Desktop shortcuts
  CreateShortCut "$SMPROGRAMS\${PRODUCT_NAME}.lnk" "$INSTDIR\lichii.exe"
  ${If} $DesktopShortcut == 1
    CreateShortCut "$DESKTOP\${PRODUCT_NAME}.lnk" "$INSTDIR\lichii.exe"
  ${EndIf}
SectionEnd

Section -Post
  WriteUninstaller "$INSTDIR\uninst.exe"

  WriteRegStr HKCU "${PRODUCT_DIR_REGKEY}" "" "$INSTDIR\lichii.exe"
  WriteRegStr HKCU "${PRODUCT_DIR_REGKEY}" "Path" "$INSTDIR"

  ; Write metadata for Apps & Features / Add or Remove Programs (per-user HKCU)
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "DisplayName" "${PRODUCT_NAME}"
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "DisplayVersion" "${PRODUCT_VERSION}"
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "UninstallString" '"$INSTDIR\uninst.exe"'
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\uninst.exe" /S'
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "DisplayIcon" "$INSTDIR\lichii.exe,0"
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "URLInfoAbout" "${PRODUCT_WEB_SITE}"
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "Publisher" "${PRODUCT_PUBLISHER}"
  WriteRegStr HKCU "${PRODUCT_UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegDWORD HKCU "${PRODUCT_UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${PRODUCT_UNINST_KEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${PRODUCT_UNINST_KEY}" "EstimatedSize" "$0"

  ; Register our per-user ProgID with properly quoted "%1" for paths containing spaces.
  WriteRegStr HKCU "Software\Classes\${PRODUCT_PROGID}" "" "${PRODUCT_NAME} Game File"
  WriteRegStr HKCU "Software\Classes\${PRODUCT_PROGID}\DefaultIcon" "" '"$INSTDIR\lichii.exe",0'
  WriteRegStr HKCU "Software\Classes\${PRODUCT_PROGID}\shell\open\command" "" '"$INSTDIR\lichii.exe" "%1"'

  ${If} $RegisterFileAssoc == 1
    WriteRegStr HKCU "Software\Classes\.nsp" "" "${PRODUCT_PROGID}"
    WriteRegStr HKCU "Software\Classes\.nsp\OpenWithProgids" "${PRODUCT_PROGID}" ""
    WriteRegStr HKCU "Software\Classes\.xci" "" "${PRODUCT_PROGID}"
    WriteRegStr HKCU "Software\Classes\.xci\OpenWithProgids" "${PRODUCT_PROGID}" ""
    WriteRegStr HKCU "Software\Classes\.nro" "" "${PRODUCT_PROGID}"
    WriteRegStr HKCU "Software\Classes\.nro\OpenWithProgids" "${PRODUCT_PROGID}" ""
    WriteRegStr HKCU "Software\Classes\.kip" "" "${PRODUCT_PROGID}"
    WriteRegStr HKCU "Software\Classes\.kip\OpenWithProgids" "${PRODUCT_PROGID}" ""
  ${EndIf}
SectionEnd

Section Uninstall
  Call un.EnsureNotRunning

  Delete "$DESKTOP\${PRODUCT_NAME}.lnk"
  Delete "$SMPROGRAMS\${PRODUCT_NAME}.lnk"

  ; Read the shared install-manifest.txt (written by the NSIS installer and kept up to date by
  ; UpdateInstaller::Install on in-app updates). Only files listed in the manifest are deleted,
  ; and parent directories are pruned non-recursively so portable user/ data is never touched.
  ${If} ${FileExists} "$INSTDIR\install-manifest.txt"
    ClearErrors
    FileOpen $0 "$INSTDIR\install-manifest.txt" r
    ${IfNot} ${Errors}
      ${Do}
        ClearErrors
        FileRead $0 $1
        ${If} ${Errors}
          ${ExitDo}
        ${EndIf}

        ; Strip trailing CR/LF characters
        ${Do}
          StrCpy $2 $1 1 -1
          ${If} $2 == "$\r"
          ${OrIf} $2 == "$\n"
            StrCpy $1 $1 -1
          ${Else}
            ${ExitDo}
          ${EndIf}
        ${Loop}

        ${If} $1 != ""
          Push $1
          Call un.RemoveManifestFile
        ${EndIf}
      ${Loop}
      FileClose $0
    ${EndIf}
    Delete "$INSTDIR\install-manifest.txt"
  ${Else}
    ; Fallback cleanup when upgrading from an older install without install-manifest.txt.
    Delete "$INSTDIR\lichii.exe"
    Delete "$INSTDIR\eden-cli.exe"
    Delete "$INSTDIR\lichii-updater.exe"
    Delete "$INSTDIR\LICENSE.txt"
    Delete "$INSTDIR\README.md"
  ${EndIf}

  ; Clean up updater-owned rollback backup and lock files (UpdateInstaller never stores user/ here).
  Delete "$INSTDIR\lichii.exe.lock"
  RMDir /r "$INSTDIR\.update-backup"
  RMDir /r "$INSTDIR\.update-staging"

  Delete "$INSTDIR\uninst.exe"
  ; Non-recursive RMDir removes $INSTDIR only if empty, preserving user data.
  RMDir "$INSTDIR"

  !insertmacro UNREGISTER_EXTENSION ".nsp"
  !insertmacro UNREGISTER_EXTENSION ".xci"
  !insertmacro UNREGISTER_EXTENSION ".nro"
  !insertmacro UNREGISTER_EXTENSION ".kip"
  DeleteRegKey HKCU "Software\Classes\${PRODUCT_PROGID}"
  DeleteRegKey HKCU "Software\Classes\${PRODUCT_NAME}"

  DeleteRegKey HKCU "${PRODUCT_UNINST_KEY}"
  DeleteRegKey HKCU "${PRODUCT_DIR_REGKEY}"

  SetAutoClose true
SectionEnd
