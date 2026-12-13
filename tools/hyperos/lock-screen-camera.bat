@echo off
rem Rawr 17U: HyperOS's lock screen camera shortcut (bottom right) opens Rawr instead of Xiaomi's camera.
rem Usage: lock-screen-camera.bat release | debug | stock
rem Needs adb (in PATH, or set ADB=path\to\adb.exe), USB debugging and, while it runs, Developer options >
rem "USB debugging (Security settings)". The first run saves the current shortcut to lock-screen-camera-backup.txt
rem (next to this script); "stock" puts it back. The entry keeps Xiaomi's camera icon and name (they are read from
rem com.android.camera) and only its target points at Rawr's CameraIntentActivity, which asks to unlock first.
setlocal
if "%ADB%"=="" set ADB=adb
set HERE=%~dp0
set BACKUP=%HERE%lock-screen-camera-backup.txt
if /i "%~1"=="release" (set JSON=%HERE%lock-screen-camera-release.json) else if /i "%~1"=="debug" (set JSON=%HERE%lock-screen-camera-debug.json) else if /i "%~1"=="stock" (set JSON=%BACKUP%) else (
    echo Usage: %~nx0 release ^| debug ^| stock
    exit /b 1
)
if /i "%~1"=="stock" if not exist "%BACKUP%" (
    echo No backup yet: %BACKUP%
    exit /b 1
)
if /i not "%~1"=="stock" if not exist "%BACKUP%" "%ADB%" shell settings get secure keyguard_shortcut_right > "%BACKUP%"
"%ADB%" push "%JSON%" /data/local/tmp/rawr-lock-screen-camera.json || exit /b 1
"%ADB%" shell "settings put secure keyguard_shortcut_right \"$(cat /data/local/tmp/rawr-lock-screen-camera.json)\""
"%ADB%" shell rm /data/local/tmp/rawr-lock-screen-camera.json
echo ---- lock screen shortcut now:
"%ADB%" shell settings get secure keyguard_shortcut_right
endlocal
