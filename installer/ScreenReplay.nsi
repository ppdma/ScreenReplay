; ScreenReplay NSIS installer script (NSIS 3.x, Unicode).
; Build: makensis /DAPP_VERSION=0.1.0 /DOUT_DIR=..\dist ScreenReplay.nsi
; Requires the staged folder ..\dist\ScreenReplay-<version>-win64 produced by scripts\package.ps1.

Unicode true
!include "MUI2.nsh"

!ifndef APP_VERSION
    !define APP_VERSION "0.4.0"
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
!define MUI_FINISHPAGE_RUN_TEXT "Запустить ${APP_NAME}"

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

Section "ScreenReplay (обязательно)" SecMain
    SectionIn RO
    SetOutPath "$INSTDIR"
    File /r "${STAGE_DIR}\*.*"
    ; Installed builds keep settings in %LOCALAPPDATA%, not next to the executable.
    Delete "$INSTDIR\portable.flag"
    Delete "$INSTDIR\Портативная версия.txt"
    WriteUninstaller "$INSTDIR\Uninstall.exe"

    CreateDirectory "$SMPROGRAMS\${APP_NAME}"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\Обрезка и галерея (CLI).lnk" "$INSTDIR\sr_cli.exe" "--help"
    CreateShortCut "$SMPROGRAMS\${APP_NAME}\Удалить ${APP_NAME}.lnk" "$INSTDIR\Uninstall.exe"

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

Section "Ярлык на рабочем столе" SecDesktop
    CreateShortCut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}"
SectionEnd

Section "Запускать вместе с Windows (свёрнутым в трей)" SecAuto
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "ScreenReplay" '$\"$INSTDIR\${APP_EXE}$\" --minimized'
SectionEnd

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
