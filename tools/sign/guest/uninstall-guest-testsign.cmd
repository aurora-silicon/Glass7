@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM Glass7 NT6 x64 Disposable Guest Kernel Test-Signing Rollback / Uninstaller
REM Removes the public test certificate by SHA-1 thumbprint from LocalMachine\Root
REM and LocalMachine\TrustedPublisher and disables Test Mode via
REM 'bcdedit /set testsigning off'.

set "CONFIRM_DISPOSABLE=0"
set "TARGET_SHA1="

:parse_args
if "%~1"=="" goto args_done
if /I "%~1"=="--disposable-nt6-x64-guest" (
    set "CONFIRM_DISPOSABLE=1"
    shift /1
    goto parse_args
)
if /I "%~1"=="--sha1" (
    if "%~2"=="" goto usage_err
    set "TARGET_SHA1=%~2"
    shift /1
    shift /1
    goto parse_args
)
if /I "%~1"=="-h" goto usage
if /I "%~1"=="--help" goto usage
if /I "%~1"=="/?" goto usage
echo ERROR: Unknown argument: %~1
goto usage_err

:args_done
if not "%CONFIRM_DISPOSABLE%"=="1" (
    echo REFUSED: Run ONLY inside the disposable Windows NT6 x64 guest with:
    echo   %~nx0 --disposable-nt6-x64-guest [--sha1 ^<40-hex-thumbprint^>]
    exit /b 2
)

%SystemRoot%\System32\fltmc.exe >nul 2>&1
if errorlevel 1 (
    echo ERROR: Administrator privileges are required.
    exit /b 3
)

set "SYS_BIN=%SystemRoot%\System32"
if /I "%PROCESSOR_ARCHITECTURE%"=="AMD64" (
    set "IS_X64=1"
) else if /I "%PROCESSOR_ARCHITEW6432%"=="AMD64" (
    set "IS_X64=1"
    if exist "%SystemRoot%\Sysnative\bcdedit.exe" set "SYS_BIN=%SystemRoot%\Sysnative"
) else (
    set "IS_X64=0"
)
if not "%IS_X64%"=="1" (
    echo ERROR: Expected AMD64 (x64) guest.
    exit /b 4
)

set "CERTUTIL=%SYS_BIN%\certutil.exe"
set "BCDEDIT=%SYS_BIN%\bcdedit.exe"
set "REGEXE=%SYS_BIN%\reg.exe"

"%REGEXE%" query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentMajorVersionNumber >nul 2>&1
if not errorlevel 1 (
    echo REFUSED: Detected Windows 10/11. Restricted strictly to disposable NT 6.x x64 guests.
    exit /b 5
)

set "SCRIPT_DIR=%~dp0"
set "THUMB_FILE=%SCRIPT_DIR%..\cert\thumbprints.txt"
if "%TARGET_SHA1%"=="" if exist "%THUMB_FILE%" (
    for /f "usebackq tokens=1,* delims==" %%A in ("%THUMB_FILE%") do (
        if /I "%%A"=="CERT_SHA1" set "TARGET_SHA1=%%B"
    )
)
if "%TARGET_SHA1%"=="" (
    echo ERROR: Missing certificate SHA-1 thumbprint ^(pass --sha1 ^<hex^> or keep ..\cert\thumbprints.txt^).
    exit /b 6
)
set "TARGET_SHA1=%TARGET_SHA1: =%"

echo Removing certificate %TARGET_SHA1% from LocalMachine\TrustedPublisher...
"%CERTUTIL%" -delstore TrustedPublisher "%TARGET_SHA1%"
echo Removing certificate %TARGET_SHA1% from LocalMachine\Root...
"%CERTUTIL%" -delstore Root "%TARGET_SHA1%"

echo Disabling Test Mode via bcdedit /set testsigning off...
"%BCDEDIT%" /set testsigning off
if errorlevel 1 (
    echo ERROR: bcdedit /set testsigning off failed.
    exit /b 7
)

echo.
"%BCDEDIT%" /enum {current} | findstr /I "identifier description testsigning"
echo.
echo Rollback complete. Reboot the disposable guest to exit Test Mode.
exit /b 0

:usage
echo Usage: %~nx0 --disposable-nt6-x64-guest [--sha1 ^<40-hex-thumbprint^>]
exit /b 0

:usage_err
echo Usage: %~nx0 --disposable-nt6-x64-guest [--sha1 ^<40-hex-thumbprint^>]
exit /b 2
