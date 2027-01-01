@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "ERRORLEVEL="
rem Only staged on an offline disposable NT6 x64 image by bundle.py.
if /i not "%~dp0"=="C:\Glass7\" exit /b 64
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
cd /d "%~dp0G7LAB" || exit /b 64
if not exist "disposable.nt6" exit /b 64
if not exist "cert\thumbprints.txt" exit /b 64
if not exist "G7.SYS" exit /b 64
if exist "boot2.flag" goto boot2
call :com1 "[G7LAB] step=boot1_enter"
rem Report the desktop independently, even if guest test-signing fails.
G7REPORT.EXE
rem Set up test signing just once. A reboot is required before driver load.
if exist "attempted.flag" exit /b 65
>attempted.flag echo 1
call :com1 "[G7LAB] step=sign_start"
call "guest\install-guest-testsign.cmd" --disposable-nt6-x64-guest >install.txt 2>&1
set "sign_rc=%errorlevel%"
if not "%sign_rc%"=="0" (
  call :com1 "[G7LAB] signing_failed code=%sign_rc%"
  exit /b 66
)
>boot2.flag echo 1
call :com1 "[G7LAB] restart_for_test_mode"
"%SystemRoot%\System32\shutdown.exe" /r /t 5
set "reboot_rc=%errorlevel%"
exit /b %reboot_rc%

:boot2
call :com1 "[G7LAB] step=boot2_enter"
:probe
G7CTL.EXE start 2>&1
set "bridge=%errorlevel%"
call :com1 "[G7LAB] controller=%bridge%"
if "%bridge%"=="0" call :smc_probe
call :com1 "[G7LAB] step=work_start"
G7WORK.EXE >nul 2>&1
set "work_rc=%errorlevel%"
call :com1 "[G7LAB] step=work_done rc=%work_rc%"
if "%bridge%"=="0" if exist "NETWORK.CMD" call :network_check
if exist "display.flag" if not exist "NETWORK.CMD" call :display
if exist "G7INPUT.EXE" if not exist "NETWORK.CMD" call :input
call :com1 "[G7LAB] step=report_start"
G7REPORT.EXE
set "result=%errorlevel%"
call :com1 "[G7LAB] step=report_done rc=%result%"
if "%bridge%"=="0" call :ctl_stop
exit /b %result%

:smc_probe
call :com1 "[G7LAB] step=smc_start"
G7SMC.EXE /probe >sensors.txt 2>&1
set "smc_rc=%errorlevel%"
if not "%smc_rc%"=="0" call :com1 "[G7LAB] sensor_probe_failed"
call :com1 "[G7LAB] step=smc_done rc=%smc_rc%"
exit /b %smc_rc%

:network_check
call :com1 "[G7LAB] step=network_start"
call "NETWORK.CMD" --opt-in-dhcp --require-disposable --require-bridge --max-attempts 1 --max-seconds 90 --com1 >nul 2>&1
set "net_rc=%errorlevel%"
call :com1 "[G7LAB] step=network_done rc=%net_rc%"
exit /b %net_rc%

:display
call :com1 "[G7LAB] step=gfx_start"
G7GFX.EXE exercise /hold:1000 /max-w:1920 /max-h:1200 >gfx.txt 2>nul
set "gfx_rc=%errorlevel%"
call :com1 "[G7LAB] gfx_exit=%gfx_rc%"
2>nul (>\\.\COM1 "%SystemRoot%\System32\findstr.exe" /b /c:"LIVE_W=" /c:"LIVE_H=" /c:"LIVE_BPP=" /c:"READBACK_POINTS_PASSED=" /c:"RESTORED=" /c:"REGISTRY_UNCHANGED=" /c:"PERSISTED=" /c:"RESULT=" "gfx.txt")
exit /b 0

:input
call :com1 "[G7LAB] step=input_start"
G7INPUT.EXE
set "input_rc=%errorlevel%"
call :com1 "[G7LAB] input_exit=%input_rc%"
exit /b %input_rc%

:ctl_stop
call :com1 "[G7LAB] step=ctl_stop_start"
G7CTL.EXE stop >stop.txt 2>&1
set "stop_rc=%errorlevel%"
call :com1 "[G7LAB] step=ctl_stop_done rc=%stop_rc%"
exit /b %stop_rc%

:com1
set "g7_rc=%errorlevel%"
if "%~1"=="" exit /b %g7_rc%
2>nul (>\\.\COM1 echo %~1)
exit /b %g7_rc%
