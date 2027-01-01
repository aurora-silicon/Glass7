@echo off
setlocal EnableExtensions DisableDelayedExpansion
rem Elevated auto-logon hook, only for a disposable Windows 7 SP1 x64 lab.
if /i not "%~dp0"=="C:\Glass7\" exit /b 64
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
cd /d "%~dp0G7LAB" || exit /b 64
if not exist "disposable.nt6" exit /b 64
ver | findstr /l /c:"6.1.7601" >nul || exit /b 64
if exist vbe.done exit /b 0
if exist vbe.check goto check
if exist vbe.install exit /b 65
if exist vbe.trusted goto install
if exist vbe.attempt exit /b 65
>vbe.attempt echo 1
call :serial "[G7VBE] stage=trust"
call install-guest-testsign.cmd --disposable-nt6-x64-guest --cert "%CD%\G7VBE.CER" --expected-sha1 @THUMBPRINT@ >vbe-trust.txt 2>&1
if errorlevel 1 goto failed
>vbe.trusted echo 1
shutdown.exe /r /t 3
exit /b %errorlevel%

:install
>vbe.install echo 1
call :serial "[G7VBE] stage=install"
pnputil.exe -i -a "%CD%\g7vbe.inf" >vbe-pnp.txt 2>&1
set "rc=%errorlevel%"
call :serial "[G7VBE] pnp=%rc%"
if not "%rc%"=="0" if not "%rc%"=="3010" goto failed
>vbe.check echo 1
shutdown.exe /r /t 3
exit /b %errorlevel%

:check
>vbe.done echo 1
call :serial "[G7VBE] stage=verify"
call :serial "[G7VBE] cpus=%NUMBER_OF_PROCESSORS%"
sc.exe query G7VBE >vbe-svc.txt
findstr /c:"STATE" vbe-svc.txt >\\.\COM1
VBEGFX.EXE status >vbe-info.txt
findstr /b /c:"OS_" /c:"DISPLAY_DRIVER_CLASS=" /c:"PCI_1234_1111_SERVICE=" /c:"INSTALLED_DISPLAY_DRIVERS=" /c:"ENUM_MODES_TOTAL=" /c:"SAFE_MODE=" vbe-info.txt >\\.\COM1
findstr /r /c:"STATE *: *4 " vbe-svc.txt >nul || goto failed
findstr /x /c:"DISPLAY_DRIVER_CLASS=GLASS7_VBE_XDDM" vbe-info.txt >nul || goto failed
rem Logon may start the task before Windows permits display changes.
rem Wait only on a rejected dry run. Never repeat a live switch on failure.
set "attempt=0"
:ready
set /a attempt+=1 >nul
VBEGFX.EXE test 1280 800 32 /dryrun >vbe-ready.txt
set "rc=%errorlevel%"
findstr /b /c:"CDS_TEST_STATUS=" vbe-ready.txt >\\.\COM1
if "%rc%"=="0" goto exercise_modes
findstr /x /c:"REASON=CDS_TEST_REJECTED" vbe-ready.txt >nul || goto failed
if %attempt% geq 16 goto failed
ping.exe -n 3 127.0.0.1 >nul 2>&1
goto ready

:exercise_modes
call :exercise 1280 800 || goto failed
call :exercise 1728 1117 || goto failed
call :exercise 1920 1080 || goto failed
call :serial "[G7VBE] result=PASS"
shutdown.exe /r /t 3
exit /b %errorlevel%

:failed
call :serial "[G7VBE] result=FAIL"
shutdown.exe /s /t 3
exit /b 1

:exercise
call :serial "[G7VBE] max_width=%1"
VBEGFX.EXE exercise /hold:3000 /max-w:%1 /max-h:%2 >vbe-%1.txt
set "rc=%errorlevel%"
findstr /b /c:"SAVED_" /c:"LIVE_" /c:"READBACK_" /c:"REGISTRY_UNCHANGED=" /c:"RESTORED=" /c:"PERSISTED=" /c:"RESULT=" /c:"REASON=" vbe-%1.txt >\\.\COM1
exit /b %rc%

:serial
>\\.\COM1 echo %~1
exit /b 0
