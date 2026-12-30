@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM Glass7 NT6 AMD64 Disposable Guest Network Package Rollback / Uninstaller
REM Removes any staged g7net.inf OEM driver package(s) via inbox pnputil -e / -f -d,
REM removes the pinned public test certificate from Root and TrustedPublisher, and
REM disables Test Mode via 'bcdedit /set testsigning off'.

set "CONFIRM_DISPOSABLE=0"

:parse_args
if "%~1"=="" goto args_done
if /I "%~1"=="--disposable-nt6-x64-guest" (
    set "CONFIRM_DISPOSABLE=1"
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
    echo REFUSED: Run ONLY inside the disposable Windows NT 6.0-6.3 x64 guest with:
    echo   %~nx0 --disposable-nt6-x64-guest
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
    echo ERROR: Expected AMD64 ^(x64^) guest.
    exit /b 4
)

set "PNPUTIL=%SYS_BIN%\pnputil.exe"
set "REGEXE=%SYS_BIN%\reg.exe"

"%REGEXE%" query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentMajorVersionNumber >nul 2>&1
if not errorlevel 1 (
    echo REFUSED: Detected Windows 10/11. Restricted strictly to disposable NT 6.0-6.3 x64 guests.
    exit /b 5
)

echo Checking Driver Store for staged g7net.inf OEM packages...
set "CUR_OEM="
for /f "usebackq tokens=1,* delims=:" %%A in (`"%PNPUTIL%" -e 2^>nul`) do (
    set "K=%%A"
    set "V=%%B"
    if /I "!K:~0,14!"=="Published name" (
        for /f "tokens=1" %%N in ("!V!") do set "CUR_OEM=%%N"
    )
    if /I "!K:~0,19!"=="Driver package prov" (
        echo !V! | findstr /I "Aurora Silicon" >nul 2>&1
        if not errorlevel 1 if defined CUR_OEM (
            if exist "%SystemRoot%\inf\!CUR_OEM!" (
                findstr /I "g7net.sys" "%SystemRoot%\inf\!CUR_OEM!" >nul 2>&1
                if not errorlevel 1 (
                    echo Removing staged driver package !CUR_OEM!...
                    "%PNPUTIL%" -f -d "!CUR_OEM!"
                )
            )
        )
    )
)

set "SCRIPT_DIR=%~dp0"
if exist "%SCRIPT_DIR%uninstall-guest-testsign.cmd" (
    echo.
    echo Removing disposable test certificate and disabling Test Mode...
    call "%SCRIPT_DIR%uninstall-guest-testsign.cmd" --disposable-nt6-x64-guest
    exit /b !errorlevel!
)
echo ERROR: Missing "%SCRIPT_DIR%uninstall-guest-testsign.cmd".
exit /b 6

:usage
echo Usage: %~nx0 --disposable-nt6-x64-guest
exit /b 0

:usage_err
echo Usage: %~nx0 --disposable-nt6-x64-guest
exit /b 2
