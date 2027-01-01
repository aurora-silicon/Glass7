@echo off
setlocal EnableExtensions DisableDelayedExpansion
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
ver | findstr /l "6.1.7601" >nul || exit /b 64
if not exist "C:\Glass7\G7LAB\disposable.nt6" exit /b 64
sc query vm3dmp | findstr /r /c:": *4 " >nul || exit /b 65
if not exist "%windir%\Resources\Themes\aero.theme" exit /b 66
"%SystemRoot%\System32\winsat.exe" dwm || exit /b 67
start "" "%windir%\Resources\Themes\aero.theme"
echo After the theme loads, run VERIFY.CMD from this CD.
exit /b 0
