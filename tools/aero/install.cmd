@echo off
setlocal EnableExtensions DisableDelayedExpansion
rem Run elevated on the separate Windows 7 SP1 x64 lab copy.
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
ver | findstr /l "6.1.7601" >nul || exit /b 64
if not exist "C:\Glass7\G7LAB\disposable.nt6" exit /b 64
reg query HKLM\SYSTEM\CurrentControlSet\Enum\PCI | findstr /i /l "VEN_15AD&DEV_0405" >nul || exit /b 65
if not exist "%~dp0driver\vm3d.inf" exit /b 66
"%SystemRoot%\System32\pnputil.exe" -i -a "%~dp0driver\vm3d.inf"
set "rc=%errorlevel%"
if "%rc%"=="0" goto done
if not "%rc%"=="3010" exit /b %rc%
:done
echo Restart Windows, then run GLASS.CMD from this CD.
exit /b 0
