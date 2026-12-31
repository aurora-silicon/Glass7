@echo off
setlocal EnableExtensions DisableDelayedExpansion
rem One-time install on the offline desktop from private, read-only setup media.
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
if /i not "%ProgramFiles%"=="C:\Program Files" exit /b 64
if not exist "C:\Glass7\G7LAB\G7DONE.OK" exit /b 65
set "src="
for %%d in (D E F G H) do if exist "%%d:\G7CTRL.TAG" set "src=%%d:"
if not defined src exit /b 66
set "dest=%ProgramFiles%\Glass7 Control"
if exist "%dest%" exit /b 67
mkdir "%dest%" || exit /b 68
icacls "%dest%" /inheritance:r /grant:r "*S-1-5-18:(OI)(CI)F" "*S-1-5-32-544:(OI)(CI)F" >nul || exit /b 69
mkdir "%dest%\Display" || exit /b 70
for %%f in (PAIR.BIN G7MAINT.EXE) do (
    copy /b "%src%\%%f" "%dest%\%%f" >nul || exit /b 71
    fc /b "%src%\%%f" "%dest%\%%f" >nul || exit /b 72
)
echo [G7CTL] installed >\\.\COM1
"%SystemRoot%\System32\shutdown.exe" /s /t 3
exit /b %errorlevel%
