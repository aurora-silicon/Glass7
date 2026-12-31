@echo off
setlocal EnableExtensions DisableDelayedExpansion
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
ver | findstr /l "6.1.7601" >nul || exit /b 64
if not exist "C:\Glass7\G7LAB\disposable.nt6" exit /b 64
set "result=0"
call :measure G7D3D
call :measure G7D11
call :measure G7GLASS
echo G7AERO end=%result% >\\.\COM1
exit /b %result%

:measure
set "file=%TEMP%\%~1-%RANDOM%-%RANDOM%.txt"
if exist "%file%" (
    set "result=1"
    exit /b 68
)
set "options="
if "%~1"=="G7D3D" set "options=--require-wddm --require-aero --require-shader --require-system-d3d9"
"%~dp0%~1.EXE" %options% >"%file%" 2>&1
set "rc=%errorlevel%"
type "%file%"
type "%file%" >\\.\COM1
del "%file%"
echo G7AERO name=%~1 rc=%rc% >\\.\COM1
if not "%rc%"=="0" set "result=1"
exit /b 0
