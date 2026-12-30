@echo off
setlocal EnableExtensions
rem Only staged on an offline disposable NT6 x64 image by bundle.py.
if /i not "%~dp0"=="C:\Glass7\" exit /b 64
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
cd /d "%~dp0G7LAB" || exit /b 64
if not exist disposable.nt6 exit /b 64
if not exist cert\thumbprints.txt exit /b 64
if not exist G7.SYS exit /b 64
if exist boot2.flag goto probe
rem Report the desktop independently, even if guest test-signing fails.
G7REPORT.EXE
rem Set up test signing just once. A reboot is required before driver load.
if exist attempted.flag exit /b 65
echo 1 >attempted.flag
call guest\install-guest-testsign.cmd --disposable-nt6-x64-guest >install.txt 2>&1
if errorlevel 1 (
  echo [G7LAB] signing_failed code=%errorlevel% >\\.\COM1 2>nul
  exit /b 66
)
echo 1 >boot2.flag
echo [G7LAB] restart_for_test_mode >\\.\COM1 2>nul
shutdown.exe /r /t 5
exit /b %errorlevel%
:probe
G7CTL.EXE start 2>&1
set "bridge=%errorlevel%"
echo [G7LAB] controller=%bridge% >\\.\COM1 2>nul
if "%bridge%"=="0" (
  G7SMC.EXE /probe >sensors.txt 2>&1
  if errorlevel 1 echo [G7LAB] sensor_probe_failed >\\.\COM1 2>nul
)
G7WORK.EXE >nul 2>&1
if "%bridge%"=="0" if exist NETWORK.CMD call NETWORK.CMD --opt-in-dhcp --require-disposable --require-bridge --max-attempts 1 --max-seconds 90 --com1 >nul 2>&1
if exist display.flag if not exist NETWORK.CMD call :display
G7REPORT.EXE
set "result=%errorlevel%"
if "%bridge%"=="0" G7CTL.EXE stop >stop.txt 2>&1
exit /b %result%

:display
G7GFX.EXE exercise /hold:1000 /max-w:1920 /max-h:1200 >gfx.txt 2>nul
echo [G7LAB] gfx_exit=%errorlevel% >\\.\COM1 2>nul
%SystemRoot%\System32\findstr.exe /b /c:"LIVE_W=" /c:"LIVE_H=" /c:"LIVE_BPP=" /c:"READBACK_POINTS_PASSED=" /c:"RESTORED=" /c:"REGISTRY_UNCHANGED=" /c:"PERSISTED=" /c:"RESULT=" gfx.txt >\\.\COM1 2>nul
exit /b 0
