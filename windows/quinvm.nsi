; quinvm.nsi -- the installer: windows/make-installer.sh makes it. For this Windows account only, so it needs no password.
Unicode true
Target amd64-unicode
!include MUI2.nsh
!include LogicLib.nsh
!include StrFunc.nsh
${StrStr}
Name "QuinVM"
OutFile "${OUT}"
InstallDir "$LOCALAPPDATA\Programs\QuinVM"             ; always this one, so that taking it away can never hit anything else
RequestExecutionLevel user
SetCompressor /SOLID lzma
ShowInstDetails nevershow
ShowUninstDetails nevershow
BrandingText " "
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "QuinVM"
VIAddVersionKey "FileDescription" "QuinVM Setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "Quin OS Team"

!define KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\QuinVM"
!define MUI_ICON "windows/quinvm.ico"
!define MUI_UNICON "windows/quinvm.ico"
!ifdef NSIS_WIN32_MAKENSIS                             ; there `File` wants backslashes
  !define PICTURE "windows\setup.bmp"
!else
  !define PICTURE "windows/setup.bmp"
!endif
!define MUI_WELCOMEFINISHPAGE_BITMAP "${PICTURE}"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${PICTURE}"
!define MUI_WELCOMEPAGE_TITLE "QuinVM"
!define MUI_WELCOMEPAGE_TEXT "Runs Quin OS in a window on this PC.$\r$\n$\r$\nQuin itself is not included. When QuinVM opens, choose your Quin disc (the .iso file) and where to keep the storage.$\r$\n$\r$\nIt is installed for your Windows account only."
!define MUI_FINISHPAGE_TITLE "QuinVM is installed"
!define MUI_FINISHPAGE_TEXT "$Finish"
!define MUI_FINISHPAGE_RUN "$INSTDIR\quinvm.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Open QuinVM"
!define MUI_FINISHPAGE_NOREBOOTSUPPORT
Var Finish
Var Problem
Var Place                                              ; where Quin's disk, the machines and their snapshots go
Var Now                                                ; where they are already; empty: there is no Quin yet
Var PlaceText
!insertmacro MUI_PAGE_WELCOME
!define MUI_DIRECTORYPAGE_VARIABLE $Place
!define MUI_PAGE_HEADER_TEXT "Where should your machines be kept?"
!define MUI_PAGE_HEADER_SUBTEXT "Choose a drive with enough room."
!define MUI_DIRECTORYPAGE_TEXT_TOP "$PlaceText"
!define MUI_DIRECTORYPAGE_TEXT_DESTINATION "Folder for machines"
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE PlaceChosen
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; A program that runs cannot be replaced.
!macro Closed un
Function ${un}Closed
  again:
  ${If} ${FileExists} "$INSTDIR\quinvm.exe"
    ClearErrors
    FileOpen $0 "$INSTDIR\quinvm.exe" a
    ${If} ${Errors}
      MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "QuinVM is still open. Switch off Quin and close QuinVM first." /SD IDCANCEL IDRETRY again
      Abort
    ${EndIf}
    FileClose $0
  ${EndIf}
FunctionEnd
!macroend
!insertmacro Closed ""
!insertmacro Closed "un."

Function .onInit
  ReadRegStr $0 HKLM "SOFTWARE\Microsoft\Windows NT\CurrentVersion" "CurrentBuildNumber"
  ${If} $0 < 19041
    MessageBox MB_OK|MB_ICONSTOP "QuinVM needs Windows 10 version 2004 or newer, or Windows 11." /SD IDOK
    Abort
  ${EndIf}
  StrCpy $INSTDIR "$LOCALAPPDATA\Programs\QuinVM"     ; whatever the command line said
  Call ReadPlace
  ${If} ${FileExists} "$Place\Quin\quin_disk.qcow2"
  ${OrIf} ${FileExists} "$Place\machines\*.*"
    StrCpy $Now $Place
    StrCpy $PlaceText "Quin is in this folder now. Leave it as it is to keep it there. If you choose another one, Setup moves Quin, your machines and their snapshots to it, with everything in them.$\r$\n$\r$\nThe disk can grow up to 32 GB. Snapshots need more room."
  ${Else}
    StrCpy $PlaceText "Your machines, with their disks and snapshots, go into this folder. A disk starts small and grows as you fill Quin. For each machine you can also choose another folder later.$\r$\n$\r$\nQuinVM itself is small and always goes to your Windows account."
  ${EndIf}
FunctionEnd

; $Place from place.txt, before there is a program to ask. The file is UTF-8, which FileRead does not know.
Function ReadPlace
  StrCpy $Place "$LOCALAPPDATA\QuinVM"
  System::Call 'kernel32::CreateFileW(w "$LOCALAPPDATA\QuinVM\place.txt", i 0x80000000, i 3, p 0, i 3, i 0, p 0) p.r0'
  ${If} $0 P= -1
    Return
  ${EndIf}
  System::Alloc 4096                                   ; all zeros
  Pop $1
  System::Call 'kernel32::ReadFile(p r0, p r1, i 4000, *i .r2, p 0)'
  System::Call 'kernel32::CloseHandle(p r0)'
  System::Call 'kernel32::MultiByteToWideChar(i 65001, i 0, p r1, i -1, w .r3, i ${NSIS_MAX_STRLEN})'
  System::Free $1
  ${Do}
    StrCpy $4 $3 1 -1
    ${If} $4 != "$\n"
    ${AndIf} $4 != "$\r"
      ${Break}
    ${EndIf}
    StrCpy $3 $3 -1
  ${Loop}
  ${If} $3 != ""
    System::Call 'kernel32::GetFullPathNameW(w r3, i ${NSIS_MAX_STRLEN}, w .r4, p 0)'     ; with backslashes
    StrCpy $Place $4
  ${EndIf}
FunctionEnd

; $Place as the program knows it. It comes in a file, because nsExec spoils letters with accents.
!macro AskProgram un
Function ${un}AskProgram
  Push $0
  Push $1
  InitPluginsDir
  StrCpy $Place "$LOCALAPPDATA\QuinVM"
  nsExec::Exec '"$INSTDIR\quinvm.com" place --to "$PLUGINSDIR\place"'
  Pop $0
  ${If} $0 == 0
    FileOpen $1 "$PLUGINSDIR\place" r
    FileReadUTF16LE $1 $Place
    FileClose $1
  ${EndIf}
  Pop $1
  Pop $0
FunctionEnd
!macroend
!insertmacro AskProgram ""
!insertmacro AskProgram "un."

Function PlaceChosen
  StrLen $0 $Place
  ${If} $0 < 4
    MessageBox MB_OK|MB_ICONEXCLAMATION "Choose a folder on the drive, like $Place\QuinVM."
    Abort
  ${EndIf}
  ${If} $Now != ""
  ${AndIf} $Place != $Now
    Call Closed
    MessageBox MB_YESNO|MB_ICONQUESTION "Move Quin with everything in it?$\r$\n$\r$\nFrom: $Now$\r$\nTo: $Place$\r$\n$\r$\nSetup copies it, compares the copy with the original, and only then deletes the original. A full disk can take some minutes." IDYES yes
    Abort
    yes:
  ${EndIf}
FunctionEnd

; It takes away the folder it lies in, so that has to be ours.
Function un.onInit
  ${If} $INSTDIR != "$LOCALAPPDATA\Programs\QuinVM"
    MessageBox MB_OK|MB_ICONSTOP "This is not where QuinVM was installed. Remove it from Windows' Settings, under Apps." /SD IDOK
    Abort
  ${EndIf}
FunctionEnd

Section
  Call Closed
  RMDir /r "$INSTDIR"
  SetOutPath "$INSTDIR"
!ifdef NSIS_WIN32_MAKENSIS
  File /r "${APP}\*"
!else
  File /r "${APP}/*"
!endif
  WriteUninstaller "$INSTDIR\Uninstall.exe"

  ; Where Quin goes. The program keeps that itself, and moves what is there already.
  ${If} $Now != ""
  ${AndIf} $Place != $Now
    DetailPrint "Moving Quin. A full disk takes some minutes."
  ${EndIf}
  nsExec::ExecToStack '"$INSTDIR\quinvm.com" place "$Place"'
  Pop $0
  Pop $1
  StrCpy $2 $Place
  Call AskProgram
  ${If} $0 != 0
    MessageBox MB_OK|MB_ICONEXCLAMATION "Quin cannot be kept in $2.$\r$\n$\r$\n$1$\r$\nIt stays in $Place, and nothing in it was changed." /SD IDOK
  ${EndIf}

  SetOutPath "$INSTDIR"
!ifdef NSIS_WIN32_MAKENSIS
  File "windows\Shortcuts.txt"
!else
  File "windows/Shortcuts.txt"
!endif

  CreateDirectory "$SMPROGRAMS\QuinVM"
  CreateShortcut "$SMPROGRAMS\QuinVM\QuinVM.lnk" "$INSTDIR\quinvm.exe"
  CreateShortcut "$SMPROGRAMS\QuinVM\Check this PC.lnk" "$SYSDIR\cmd.exe" '/k ""$INSTDIR\quinvm.com" check"' "$INSTDIR\quinvm.exe"
  CreateShortcut "$SMPROGRAMS\QuinVM\Keyboard shortcuts.lnk" "$INSTDIR\Shortcuts.txt"
  nsExec::Exec '"$INSTDIR\quinvm.com" install'
  Pop $0
  WriteRegStr HKCU "${KEY}" "DisplayName" "QuinVM"
  WriteRegStr HKCU "${KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${KEY}" "Publisher" "Quin OS Team"
  WriteRegStr HKCU "${KEY}" "DisplayIcon" "$INSTDIR\quinvm.exe"
  WriteRegStr HKCU "${KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegStr HKCU "${KEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
  WriteRegDWORD HKCU "${KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${KEY}" "NoRepair" 1
  SectionGetSize 0 $0
  WriteRegDWORD HKCU "${KEY}" "EstimatedSize" $0

  ; Can this PC run it? Only turning the Windows feature on needs an administrator, and only when the user wants it.
  StrCpy $Finish "Quin is in the Start menu under QuinVM."
  nsExec::ExecToStack '"$INSTDIR\quinvm.com" engine'
  Pop $0
  Pop $Problem
  ${If} $0 != 0
    StrCpy $Finish "$Problem"
    ; The feature may be on and Windows still told to start without its hypervisor. Then the feature is not what is missing.
    ReadRegStr $1 HKLM "SYSTEM\CurrentControlSet\Control" "SystemStartOptions"
    ${StrStr} $2 "$1" "HYPERVISORLAUNCHTYPE=OFF"
    ${If} $2 != ""
    ${AndIf} ${FileExists} "$SYSDIR\WinHvPlatform.dll"
      MessageBox MB_YESNO|MB_ICONQUESTION "Windows is set to start without its hypervisor, which QuinVM needs. Some people do that for games or for another virtual machine program.$\r$\n$\r$\nTurn it on? Windows asks for your permission, and the PC has to restart afterwards." /SD IDNO IDNO done
      ExecShellWait "runas" "$SYSDIR\bcdedit.exe" "/set hypervisorlaunchtype auto" SW_SHOWNORMAL
      StrCpy $Finish "Restart this PC now. After that, open QuinVM from the Start menu. If it still does not start, use Check this PC in the same place."
      Goto done
    ${EndIf}
    MessageBox MB_YESNO|MB_ICONQUESTION "QuinVM needs a part of Windows that is off now: Windows Hypervisor Platform.$\r$\n$\r$\nTurn it on? Windows asks for your permission, and the PC has to restart afterwards." /SD IDNO IDNO done
    ExecShellWait "runas" "$SYSDIR\dism.exe" "/online /enable-feature /featurename:HypervisorPlatform /all /norestart" SW_SHOWNORMAL
    StrCpy $Finish "Restart this PC now. After that, open QuinVM from the Start menu. If it still says that virtualization is off, use Check this PC in the same place."
    done:
  ${EndIf}
SectionEnd

Section Uninstall
  Call un.Closed
  Call un.AskProgram
  nsExec::Exec '"$INSTDIR\quinvm.com" install --undo'
  Pop $0
  Delete "$SMPROGRAMS\QuinVM\QuinVM.lnk"
  Delete "$SMPROGRAMS\QuinVM\Check this PC.lnk"
  Delete "$SMPROGRAMS\QuinVM\Keyboard shortcuts.lnk"
  RMDir "$SMPROGRAMS\QuinVM"
  DeleteRegKey HKCU "${KEY}"
  SetOutPath "$TEMP"
  RMDir /r "$INSTDIR"
  MessageBox MB_OK "Your machines and their disks are still there, in$\r$\n$Place$\r$\n$\r$\nDelete that folder if you do not want them any more." /SD IDOK
SectionEnd
