; ScreenReplay NSIS installer script (NSIS 3.x, Unicode).
; Build: makensis /DAPP_VERSION=0.1.0 /DOUT_DIR=..\dist ScreenReplay.nsi
; Requires the staged folder ..\dist\ScreenReplay-<version>-win64 produced by scripts\package.ps1.

Unicode true
!include "MUI2.nsh"

!ifndef APP_VERSION
    !define APP_VERSION "0.10.1"
!endif
!ifndef OUT_DIR
    !define OUT_DIR "..\dist"
!endif
!define APP_NAME "ScreenReplay"
!define APP_EXE "ScreenReplay.exe"
!define COMPANY "ScreenReplay"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\ScreenReplay"
!define STAGE_DIR "..\dist\ScreenReplay-${APP_VERSION}-win64"

Name "${APP_NAME} ${APP_VERSION}"
OutFile "${OUT_DIR}\ScreenReplay-${APP_VERSION}-setup.exe"
InstallDir "$PROGRAMFILES64\${APP_NAME}"
InstallDirRegKey HKLM "${UNINST_KEY}" "InstallLocation"
RequestExecutionLevel admin
SetCompressor /SOLID lzma
ShowInstDetails show
ShowUninstDetails show

!define MUI_ICON "..\res\ScreenReplay.ico"
!define MUI_UNICON "..\res\ScreenReplay.ico"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_EXE}"
!define MUI_FINISHPAGE_RUN_TEXT "$(FINISH_RUN)"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "Russian"
!insertmacro MUI_LANGUAGE "English"

LangString DESC_SecMain ${LANG_RUSSIAN} "Основные файлы ScreenReplay, документация и библиотеки FFmpeg."
LangString DESC_SecMain ${LANG_ENGLISH} "ScreenReplay core files, documentation and FFmpeg libraries."
LangString DESC_SecDesktop ${LANG_RUSSIAN} "Создать ярлык ScreenReplay на рабочем столе."
LangString DESC_SecDesktop ${LANG_ENGLISH} "Create a ScreenReplay desktop shortcut."
LangString DESC_SecAuto ${LANG_RUSSIAN} "Добавить ScreenReplay в автозагрузку Windows (запуск свёрнутым в трей)."
LangString DESC_SecAuto ${LANG_ENGLISH} "Add ScreenReplay to Windows startup (starts minimized to the tray)."

Section "ScreenReplay" SecMain
    SectionIn RO
    SetOutPath "$INSTDIR"
    File /r "${STAGE_DIR}\*.*"
    ; Installed builds keep settings in %LOCALAPPDATA%, not next to the executable.
    Delete "$INSTDIR\portable.flag"
    Delete "$INSTDIR\Портативная версия.txt"
    WriteUninstaller "$INSTDIR\Uninstall.exe"

    CreateDirectory "$SMPROGRAMS\${APP_NAME}"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\$(LINK_CLI).lnk" "$INSTDIR\sr_cli.exe" "--help"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\$(LINK_UNINSTALL).lnk" "$INSTDIR\Uninstall.exe"

    WriteRegStr HKLM "${UNINST_KEY}" "DisplayName" "${APP_NAME}"
    WriteRegStr HKLM "${UNINST_KEY}" "DisplayVersion" "${APP_VERSION}"
    WriteRegStr HKLM "${UNINST_KEY}" "Publisher" "${COMPANY}"
    WriteRegStr HKLM "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
    WriteRegStr HKLM "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\${APP_EXE}"
    WriteRegStr HKLM "${UNINST_KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
    WriteRegStr HKLM "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\Uninstall.exe" /S'
    WriteRegDWORD HKLM "${UNINST_KEY}" "NoModify" 1
    WriteRegDWORD HKLM "${UNINST_KEY}" "NoRepair" 1
SectionEnd

Section "Desktop shortcut" SecDesktop
    CreateShortCut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}"
SectionEnd

Section "Run with Windows (minimized to tray)" SecAuto
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "ScreenReplay" '$\"$INSTDIR\${APP_EXE}$\" --minimized'
SectionEnd

LangString FINISH_RUN ${LANG_RUSSIAN} "Запустить ${APP_NAME}"
LangString FINISH_RUN ${LANG_ENGLISH} "Launch ${APP_NAME}"
LangString LINK_CLI ${LANG_RUSSIAN} "Обрезка и галерея (CLI)"
LangString LINK_CLI ${LANG_ENGLISH} "Trim and gallery (CLI)"
LangString LINK_UNINSTALL ${LANG_RUSSIAN} "Удалить ${APP_NAME}"
LangString LINK_UNINSTALL ${LANG_ENGLISH} "Uninstall ${APP_NAME}"
LangString SEC_MAIN ${LANG_RUSSIAN} "ScreenReplay (обязательно)"
LangString SEC_MAIN ${LANG_ENGLISH} "ScreenReplay (required)"
LangString SEC_DESKTOP ${LANG_RUSSIAN} "Ярлык на рабочем столе"
LangString SEC_DESKTOP ${LANG_ENGLISH} "Desktop shortcut"
LangString SEC_AUTO ${LANG_RUSSIAN} "Запускать вместе с Windows (свёрнутым в трей)"
LangString SEC_AUTO ${LANG_ENGLISH} "Run with Windows (minimized to tray)"

Function .onInit
    ; MUI already selected the installer language from the Windows UI language.
    SectionSetText 0 "$(SEC_MAIN)"
    SectionSetText 1 "$(SEC_DESKTOP)"
    SectionSetText 2 "$(SEC_AUTO)"
FunctionEnd

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
    !insertmacro MUI_DESCRIPTION_TEXT ${SecMain} $(DESC_SecMain)
    !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} $(DESC_SecDesktop)
    !insertmacro MUI_DESCRIPTION_TEXT ${SecAuto} $(DESC_SecAuto)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Section "Uninstall"
    ; Stop running instances (best effort).
    nsExec::Exec 'taskkill /IM ${APP_EXE} /F'
    Pop $0
    Delete "$DESKTOP\${APP_NAME}.lnk"
    RMDir /r "$SMPROGRAMS\${APP_NAME}"
    DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "ScreenReplay"
    RMDir /r "$INSTDIR"
    DeleteRegKey HKLM "${UNINST_KEY}"
    ; User settings (%LOCALAPPDATA%\ScreenReplay) and recordings are intentionally preserved.
SectionEnd
