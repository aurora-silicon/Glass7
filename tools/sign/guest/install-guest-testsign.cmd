@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM Glass7 NT6 x64 Disposable Guest Kernel Test-Signing Installer
REM Installs ONLY the public test .cer into LocalMachine\Root and
REM LocalMachine\TrustedPublisher, and enables supported Windows Test Mode
REM via 'bcdedit /set testsigning on'.
REM
REM NEVER run on a host machine or production Windows installation.
REM NEVER weakens integrity checks (no nointegritychecks / no DSE bypass).

set "CONFIRM_DISPOSABLE=0"
set "CERT_FILE="
set "EXPECTED_SHA1="

:parse_args
if "%~1"=="" goto args_done
if /I "%~1"=="--disposable-nt6-x64-guest" (
    set "CONFIRM_DISPOSABLE=1"
    shift /1
    goto parse_args
)
if /I "%~1"=="--cert" (
    if "%~2"=="" goto usage_err
    set "CERT_FILE=%~2"
    shift /1
    shift /1
    goto parse_args
)
if /I "%~1"=="--expected-sha1" (
    if "%~2"=="" goto usage_err
    set "EXPECTED_SHA1=%~2"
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
    echo REFUSED: This script modifies LocalMachine certificate stores and BCD testsigning.
    echo Run ONLY inside a disposable Windows NT6 x64 guest with:
    echo   %~nx0 --disposable-nt6-x64-guest
    exit /b 2
)

REM --- Guard 1: Require Administrator elevation ---
%SystemRoot%\System32\fltmc.exe >nul 2>&1
if errorlevel 1 (
    echo ERROR: Administrator privileges are required.
    echo Open an elevated Command Prompt inside the disposable guest and re-run.
    exit /b 3
)

REM --- Guard 2: Require AMD64 architecture and resolve native 64-bit system tools ---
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
    echo ERROR: Unsupported architecture %PROCESSOR_ARCHITECTURE%. Expected AMD64.
    exit /b 4
)

set "CERTUTIL=%SYS_BIN%\certutil.exe"
set "BCDEDIT=%SYS_BIN%\bcdedit.exe"
set "REGEXE=%SYS_BIN%\reg.exe"

if not exist "%CERTUTIL%" (
    echo ERROR: Missing inbox certutil.exe at "%CERTUTIL%".
    exit /b 4
)
if not exist "%BCDEDIT%" (
    echo ERROR: Missing inbox bcdedit.exe at "%BCDEDIT%".
    exit /b 4
)

REM --- Guard 3: Refuse Windows 10/11 (NT 10+) and non-NT6 systems ---
"%REGEXE%" query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentMajorVersionNumber >nul 2>&1
if not errorlevel 1 (
    echo REFUSED: Detected Windows 10/11 ^(CurrentMajorVersionNumber present^).
    echo This script is restricted strictly to disposable NT 6.x x64 guests ^(Vista through Windows 8.1^).
    exit /b 5
)

REM Avoid cmd /c stripping quotes around the executable when FOR /F runs a
REM pipeline containing multiple quoted arguments. Use native system tools.
pushd "%SYS_BIN%" || exit /b 4
set "WIN_VER="
for /f "tokens=3" %%V in ('reg.exe query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentVersion 2^>nul ^| findstr /I "CurrentVersion"') do (
    set "WIN_VER=%%V"
)
popd
if not "%WIN_VER%"=="6.0" if not "%WIN_VER%"=="6.1" if not "%WIN_VER%"=="6.2" if not "%WIN_VER%"=="6.3" (
    echo REFUSED: Unsupported Windows CurrentVersion "%WIN_VER%" ^(expected NT 6.0..6.3^).
    exit /b 5
)
echo Target Guest OS : Windows NT %WIN_VER% x64

REM --- Resolve public .cer and optional pinned thumbprints.txt ---
set "SCRIPT_DIR=%~dp0"
if "%CERT_FILE%"=="" (
    if exist "%SCRIPT_DIR%..\cert\glass7-testsign.cer" (
        set "CERT_FILE=%SCRIPT_DIR%..\cert\glass7-testsign.cer"
    ) else if exist "%SCRIPT_DIR%glass7-testsign.cer" (
        set "CERT_FILE=%SCRIPT_DIR%glass7-testsign.cer"
    )
)
if not exist "%CERT_FILE%" (
    echo ERROR: Public certificate not found: "%CERT_FILE%"
    exit /b 6
)

set "THUMB_FILE=%SCRIPT_DIR%..\cert\thumbprints.txt"
if "%EXPECTED_SHA1%"=="" if exist "%THUMB_FILE%" (
    for /f "usebackq tokens=1,* delims==" %%A in ("%THUMB_FILE%") do (
        if /I "%%A"=="CERT_SHA1" set "EXPECTED_SHA1=%%B"
        if /I "%%A"=="CERT_NOT_BEFORE" set "CERT_NOT_BEFORE=%%B"
        if /I "%%A"=="CERT_NOT_AFTER" set "CERT_NOT_AFTER=%%B"
    )
)

REM --- Inspect certificate SHA-1 thumbprint using NT6 inbox certutil -dump ---
for %%F in ("%CERT_FILE%") do set "CERT_FILE=%%~fF"
pushd "%SYS_BIN%" || exit /b 4
set "ACTUAL_SHA1="
for /f "tokens=1,* delims=:" %%A in ('certutil.exe -dump "%CERT_FILE%" 2^>nul ^| findstr /I /C:"Cert Hash(sha1):"') do (
    set "RAW_SHA1=%%B"
    set "ACTUAL_SHA1=!RAW_SHA1: =!"
)
popd
if "%ACTUAL_SHA1%"=="" (
    echo ERROR: Could not parse SHA-1 thumbprint from "%CERT_FILE%".
    exit /b 7
)
echo Certificate File: "%CERT_FILE%"
echo Cert SHA-1      : %ACTUAL_SHA1%
if defined CERT_NOT_BEFORE echo Valid Window    : %CERT_NOT_BEFORE% -^> %CERT_NOT_AFTER%

if not "%EXPECTED_SHA1%"=="" (
    set "EXPECTED_SHA1=%EXPECTED_SHA1: =%"
    if /I not "%ACTUAL_SHA1%"=="!EXPECTED_SHA1!" (
        echo ERROR: Certificate SHA-1 thumbprint mismatch!
        echo   Expected: !EXPECTED_SHA1!
        echo   Actual  : %ACTUAL_SHA1%
        exit /b 8
    )
    echo Thumbprint Check: MATCH
)

REM --- Install public .cer into LocalMachine\Root and LocalMachine\TrustedPublisher ---
echo.
echo Installing public test certificate into LocalMachine\Root...
"%CERTUTIL%" -f -addstore Root "%CERT_FILE%"
if errorlevel 1 (
    echo ERROR: Failed to install certificate into LocalMachine\Root.
    exit /b 9
)

echo.
echo Installing public test certificate into LocalMachine\TrustedPublisher...
"%CERTUTIL%" -f -addstore TrustedPublisher "%CERT_FILE%"
if errorlevel 1 (
    echo ERROR: Failed to install certificate into LocalMachine\TrustedPublisher.
    exit /b 10
)

REM --- Enable ONLY supported Windows Test Mode ---
echo.
echo Enabling supported guest Test Mode via bcdedit /set testsigning on...
"%BCDEDIT%" /set testsigning on
if errorlevel 1 (
    echo ERROR: bcdedit /set testsigning on failed.
    exit /b 11
)

echo.
echo === Verification Summary ===
"%CERTUTIL%" -verifystore Root "%ACTUAL_SHA1%" | findstr /I "Subject: Serial Cert Hash"
"%CERTUTIL%" -verifystore TrustedPublisher "%ACTUAL_SHA1%" | findstr /I "Subject: Serial Cert Hash"
"%BCDEDIT%" /enum {current} | findstr /I "identifier description testsigning"

echo.
echo SUCCESS: Public test certificate installed and supported Test Mode enabled.
echo IMPORTANT:
echo   1. Confirm this disposable guest's system date/time is within the cert validity window.
echo   2. Reboot this disposable guest before loading g7.sys or g7net.sys.
echo   3. To roll back later, run: uninstall-guest-testsign.cmd --disposable-nt6-x64-guest
exit /b 0

:usage
echo Usage: %~nx0 --disposable-nt6-x64-guest [--cert ^<path.cer^>] [--expected-sha1 ^<hex^>]
echo.
echo Installs ONLY the public Glass7 test certificate into LocalMachine\Root and
echo LocalMachine\TrustedPublisher and runs 'bcdedit /set testsigning on'.
echo Restricted strictly to disposable Windows NT 6.x x64 guests.
exit /b 0

:usage_err
echo Usage: %~nx0 --disposable-nt6-x64-guest [--cert ^<path.cer^>] [--expected-sha1 ^<hex^>]
exit /b 2
