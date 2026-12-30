@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM Glass7 NT6 AMD64 Disposable Guest Network Package Installer
REM Supported targets: disposable Windows Vista SP2, 7 SP1, and 8.1 x64 guests ONLY.
REM
REM Workflow (two-phase standard Windows Test Mode + PnP):
REM   Phase 1 (prep):    install-netpackage-guest.cmd --disposable-nt6-x64-guest --prep-testmode
REM                      Installs ONLY the public .cer into LocalMachine\Root and
REM                      LocalMachine\TrustedPublisher and enables 'bcdedit /set testsigning on'.
REM                      Reboot the disposable guest after Phase 1.
REM   Phase 2 (install): install-netpackage-guest.cmd --disposable-nt6-x64-guest --install-pnp
REM                      Verifies active Test Mode and stages/installs ..\package\g7net.inf
REM                      via inbox 'pnputil -i -a' (Vista through 8.1 syntax).
REM
REM NEVER run on a host machine or production Windows installation.
REM NEVER weakens integrity checks (no nointegritychecks, no DSE bypass, no force-unsigned).

set "CONFIRM_DISPOSABLE=0"
set "DO_PREP=0"
set "DO_PNP=0"

:parse_args
if "%~1"=="" goto args_done
if /I "%~1"=="--disposable-nt6-x64-guest" (
    set "CONFIRM_DISPOSABLE=1"
    shift
    goto parse_args
)
if /I "%~1"=="--prep-testmode" (
    set "DO_PREP=1"
    shift
    goto parse_args
)
if /I "%~1"=="--install-pnp" (
    set "DO_PNP=1"
    shift
    goto parse_args
)
if /I "%~1"=="-h" goto usage
if /I "%~1"=="--help" goto usage
if /I "%~1"=="/?" goto usage
echo ERROR: Unknown argument: %~1
goto usage_err

:args_done
if not "%CONFIRM_DISPOSABLE%"=="1" (
    echo REFUSED: Run ONLY inside a disposable Windows NT 6.0-6.3 x64 guest with:
    echo   %~nx0 --disposable-nt6-x64-guest --prep-testmode
    echo   ^(reboot disposable guest into Test Mode^)
    echo   %~nx0 --disposable-nt6-x64-guest --install-pnp
    exit /b 2
)
if "%DO_PREP%"=="0" if "%DO_PNP%"=="0" (
    echo ERROR: Specify --prep-testmode and/or --install-pnp.
    goto usage_err
)

REM --- Guard 1: Administrator elevation ---
%SystemRoot%\System32\fltmc.exe >nul 2>&1
if errorlevel 1 (
    echo ERROR: Administrator privileges are required.
    exit /b 3
)

REM --- Guard 2: AMD64 architecture and native 64-bit inbox tool resolution ---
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
    echo ERROR: Unsupported architecture ^(%PROCESSOR_ARCHITECTURE%^). Expected AMD64 ^(x64^).
    exit /b 4
)

set "BCDEDIT=%SYS_BIN%\bcdedit.exe"
set "PNPUTIL=%SYS_BIN%\pnputil.exe"
set "REGEXE=%SYS_BIN%\reg.exe"
set "SCEXE=%SYS_BIN%\sc.exe"

if not exist "%BCDEDIT%" (
    echo ERROR: Missing inbox bcdedit.exe at "%BCDEDIT%".
    exit /b 4
)
if not exist "%PNPUTIL%" (
    echo ERROR: Missing inbox pnputil.exe at "%PNPUTIL%".
    exit /b 4
)

REM --- Guard 3: Refuse Windows 10/11 (NT 10+) and non-NT6 systems ---
"%REGEXE%" query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentMajorVersionNumber >nul 2>&1
if not errorlevel 1 (
    echo REFUSED: Detected Windows 10/11 ^(CurrentMajorVersionNumber present^).
    echo Restricted strictly to disposable NT 6.0-6.3 x64 guests ^(Vista / 7 / 8.1^).
    exit /b 5
)

set "WIN_VER="
for /f "tokens=3" %%V in ('"%REGEXE%" query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentVersion 2^>nul ^| findstr /I "CurrentVersion"') do (
    set "WIN_VER=%%V"
)
if not "%WIN_VER%"=="6.0" if not "%WIN_VER%"=="6.1" if not "%WIN_VER%"=="6.2" if not "%WIN_VER%"=="6.3" (
    echo REFUSED: Unsupported Windows CurrentVersion "%WIN_VER%" ^(expected NT 6.0..6.3^).
    exit /b 5
)
echo Target Guest OS : Windows NT %WIN_VER% x64

set "SCRIPT_DIR=%~dp0"
set "PKG_DIR=%SCRIPT_DIR%..\package"
set "INF_FILE=%PKG_DIR%\g7net.inf"
set "CAT_FILE=%PKG_DIR%\g7net.cat"
set "SYS_FILE=%PKG_DIR%\g7net.sys"

if not exist "%INF_FILE%" (
    echo ERROR: Missing INF file: "%INF_FILE%"
    exit /b 6
)
if not exist "%CAT_FILE%" (
    echo ERROR: Missing CAT file: "%CAT_FILE%"
    exit /b 6
)
if not exist "%SYS_FILE%" (
    echo ERROR: Missing SYS file: "%SYS_FILE%"
    exit /b 6
)

if "%DO_PREP%"=="1" (
    if not exist "%SCRIPT_DIR%install-guest-testsign.cmd" (
        echo ERROR: Missing helper script: "%SCRIPT_DIR%install-guest-testsign.cmd"
        exit /b 6
    )
    echo.
    echo === Phase 1: Install public test certificate and enable Test Mode ===
    call "%SCRIPT_DIR%install-guest-testsign.cmd" --disposable-nt6-x64-guest
    if errorlevel 1 exit /b !errorlevel!
    if "%DO_PNP%"=="0" (
        echo.
        echo Next step: Reboot this disposable guest into Test Mode, then run:
        echo   %~nx0 --disposable-nt6-x64-guest --install-pnp
        exit /b 0
    )
)

if "%DO_PNP%"=="1" (
    echo.
    echo === Phase 2: Verify Test Mode and install PnP driver package ===
    "%BCDEDIT%" /enum {current} | findstr /I /R "testsigning.*Yes" >nul 2>&1
    if errorlevel 1 (
        echo ERROR: Windows Test Mode is not enabled in {current} BCD entry.
        echo Run Phase 1 ^(--prep-testmode^) and reboot this disposable guest first.
        exit /b 12
    )
    echo Staging and installing "%INF_FILE%" via inbox pnputil -i -a...
    "%PNPUTIL%" -i -a "%INF_FILE%"
    if errorlevel 1 (
        echo ERROR: pnputil -i -a failed with exit code !errorlevel!.
        echo Check %SystemRoot%\inf\setupapi.dev.log for PnP/catalog verification details.
        exit /b 13
    )
    echo.
    echo Querying g7net service status ^(if PCnet PCI\VEN_1022^&DEV_2000 is present^):
    "%SCEXE%" query g7net 2>nul
    echo.
    echo SUCCESS: g7net PnP package staged/installed in disposable NT %WIN_VER% x64 guest.
)
exit /b 0

:usage
echo Usage: %~nx0 --disposable-nt6-x64-guest [--prep-testmode] [--install-pnp]
echo.
echo   --prep-testmode   Install public .cer into Root + TrustedPublisher and enable
echo                     supported 'bcdedit /set testsigning on' ^(reboot required^).
echo   --install-pnp     Verify Test Mode and install ..\package\g7net.inf via pnputil -i -a.
exit /b 0

:usage_err
echo Usage: %~nx0 --disposable-nt6-x64-guest [--prep-testmode] [--install-pnp]
exit /b 2
