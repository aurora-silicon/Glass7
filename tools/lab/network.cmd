@echo off
setlocal EnableExtensions DisableDelayedExpansion

REM Glass7 Opt-In Desktop DHCP Readiness and Recovery Tool (NT 6.0-6.3 x64)
REM Supported targets: disposable Windows Vista SP2, 7 SP1, and 8.1 x64
REM desktops on existing approved DHCP-only firmware.
REM
REM Privacy and safety contract:
REM - Strictly opt-in (--opt-in-dhcp or --status-only); fails closed otherwise.
REM - Uses G7WIFI.EXE /status verdicts for readiness; never trusts ipconfig exit
REM   codes or sleeps as proof of a lease.
REM - Never outputs or persists SSIDs, BSSIDs, IP addresses, MACs, gateways,
REM   DNS/DHCP servers, adapter names/GUIDs, hostnames, paths, profiles, or
REM   credentials. Writes zero files and makes zero static network changes.

set "MODE_NAME=NONE"
set "OPT_DHCP=0"
set "OPT_STATUS_ONLY=0"
set "OPT_REQ_BRIDGE=0"
set "OPT_REQ_DISP=0"
set "OPT_COM1=0"
set "SET_MAX_SEC=0"
set "SET_MAX_ATT=0"
set "MAX_SECONDS=90"
set "MAX_ATTEMPTS=3"
set "MAX_LOOPS=80"
set "G7WIFI_DIR_ARG="
set "WIN_VER=UNKNOWN"

set "ST_VALID=0"
set "ST_MODE="
set "ST_BRIDGE=UNKNOWN"
set "ST_WIFI=UNKNOWN"
set "ST_WIFI_CONN=0"
set "ST_DHCP_VERDICT=UNKNOWN"
set "ST_DHCP_ADAPTERS=0"
set "ST_DHCP_LINK_UP=0"
set "ST_DHCP_ENABLED=0"
set "ST_DHCP_LEASED=0"
set "ST_DHCP_STATIC=0"
set "ST_DHCP_APIPA=0"
set "ST_DHCP_GW=0"
set "ST_DHCP_DNS=0"
set "DHCP_SVC_STATE=UNKNOWN"

set "PROBES=0"
set "RENEWALS=0"
set "RELEASES=0"
set "SVC_STARTS=0"
set "ELAPSED_S=0"
set "EST_ELAPSED_S=0"
set "START_SEC="
set "LOOP_ITER=0"
set "NO_LEASE_GRACE_DONE=0"
set "NSI_START_TRIED=0"
set "DHCP_START_TRIED=0"
set "BRIDGE_RETRY_CNT=0"
set "WIFI_RETRY_CNT=0"
set "PROBE_FAIL_CNT=0"
set "UNAVAIL_RETRY_CNT=0"
set "NEED_BACKOFF=0"
set "FINAL_SETTLE_DONE=0"
set "READY=0"
set "EXIT_CODE=2"
set "REASON=BAD_ARGS"

REM --- Lone help flag prints usage and exits 0; all other invocations require strict parsing ---
if "%~2"=="" (
    if /I "%~1"=="-h" goto usage
    if /I "%~1"=="--help" goto usage
    if /I "%~1"=="/?" goto usage
)

REM --- Parse CLI arguments strictly (never echo raw argument values) ---
:parse_args
if "%~1"=="" goto args_done
if /I "%~1"=="--opt-in-dhcp" (
    if "%OPT_DHCP%"=="1" goto err_bad_args
    set "OPT_DHCP=1"
    shift /1
    goto parse_args
)
if /I "%~1"=="--status-only" (
    if "%OPT_STATUS_ONLY%"=="1" goto err_bad_args
    set "OPT_STATUS_ONLY=1"
    shift /1
    goto parse_args
)
if /I "%~1"=="--require-bridge" (
    set "OPT_REQ_BRIDGE=1"
    shift /1
    goto parse_args
)
if /I "%~1"=="--require-disposable" (
    set "OPT_REQ_DISP=1"
    shift /1
    goto parse_args
)
if /I "%~1"=="--com1" (
    set "OPT_COM1=1"
    shift /1
    goto parse_args
)
if /I "%~1"=="--max-seconds" goto arg_max_seconds
if /I "%~1"=="--max-attempts" goto arg_max_attempts
if /I "%~1"=="--g7wifi-dir" goto arg_g7wifi_dir
goto err_bad_args

:arg_max_seconds
if "%SET_MAX_SEC%"=="1" goto err_bad_args
if "%~2"=="" goto err_bad_args
call :parse_uint "%~2"
if errorlevel 1 goto err_bad_args
if %PU_NUM% LSS 10 goto err_bad_args
if %PU_NUM% GTR 240 goto err_bad_args
set "MAX_SECONDS=%PU_NUM%"
set "SET_MAX_SEC=1"
shift /1
shift /1
goto parse_args

:arg_max_attempts
if "%SET_MAX_ATT%"=="1" goto err_bad_args
if "%~2"=="" goto err_bad_args
call :parse_uint "%~2"
if errorlevel 1 goto err_bad_args
if %PU_NUM% LSS 1 goto err_bad_args
if %PU_NUM% GTR 6 goto err_bad_args
set "MAX_ATTEMPTS=%PU_NUM%"
set "SET_MAX_ATT=1"
shift /1
shift /1
goto parse_args

:arg_g7wifi_dir
if "%~2"=="" goto err_bad_args
if not "%G7WIFI_DIR_ARG%"=="" goto err_bad_args
set "G7WIFI_DIR_ARG=%~2"
shift /1
shift /1
goto parse_args

:args_done
if "%OPT_DHCP%"=="1" if "%OPT_STATUS_ONLY%"=="1" goto err_bad_args
if "%OPT_DHCP%"=="0" if "%OPT_STATUS_ONLY%"=="0" goto err_bad_args
if "%OPT_STATUS_ONLY%"=="1" if "%SET_MAX_SEC%"=="1" goto err_bad_args
if "%OPT_STATUS_ONLY%"=="1" if "%SET_MAX_ATT%"=="1" goto err_bad_args
if "%OPT_DHCP%"=="1" set "MODE_NAME=OPT_IN_DHCP"
if "%OPT_STATUS_ONLY%"=="1" set "MODE_NAME=STATUS_ONLY"

REM --- Guard 1: AMD64 architecture and native 64-bit inbox tool paths ---
set "SYS_BIN=%SystemRoot%\System32"
set "IS_X64=0"
if /I "%PROCESSOR_ARCHITECTURE%"=="AMD64" set "IS_X64=1"
if /I "%PROCESSOR_ARCHITEW6432%"=="AMD64" set "IS_X64=1"
if /I "%PROCESSOR_ARCHITEW6432%"=="AMD64" if exist "%SystemRoot%\Sysnative\reg.exe" set "SYS_BIN=%SystemRoot%\Sysnative"
if not "%IS_X64%"=="1" (
    set "EXIT_CODE=4"
    set "REASON=BAD_ARCH"
    goto finish
)

set "FLTMCEXE=%SYS_BIN%\fltmc.exe"
set "REGEXE=%SYS_BIN%\reg.exe"
set "SCEXE=%SYS_BIN%\sc.exe"
set "IPCONFIGEXE=%SYS_BIN%\ipconfig.exe"
set "PINGEXE=%SYS_BIN%\ping.exe"
set "FINDSTREXE=%SYS_BIN%\findstr.exe"

for %%T in ("%FLTMCEXE%" "%REGEXE%" "%SCEXE%" "%IPCONFIGEXE%" "%PINGEXE%" "%FINDSTREXE%") do if not exist %%T goto err_missing_tool

REM --- Guard 2: Administrator elevation ---
"%FLTMCEXE%" >nul 2>&1
if errorlevel 1 (
    set "EXIT_CODE=3"
    set "REASON=NOT_ADMIN"
    goto finish
)

REM --- Guard 3: Installed desktop Windows NT 6.0-6.3 only (refuse NT 10+ and WinPE) ---
"%REGEXE%" query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentMajorVersionNumber >nul 2>&1
if not errorlevel 1 (
    set "EXIT_CODE=5"
    set "REASON=BAD_OS"
    goto finish
)

set "WIN_VER="
pushd "%SYS_BIN%" >nul 2>&1 || goto err_missing_tool
for /f "tokens=3" %%V in ('reg.exe query "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion" /v CurrentVersion 2^>nul ^| findstr.exe /I "REG_SZ"') do set "WIN_VER=%%V"
popd
if not "%WIN_VER%"=="6.0" if not "%WIN_VER%"=="6.1" if not "%WIN_VER%"=="6.2" if not "%WIN_VER%"=="6.3" (
    set "WIN_VER=UNKNOWN"
    set "EXIT_CODE=5"
    set "REASON=BAD_OS"
    goto finish
)

"%REGEXE%" query "HKLM\SYSTEM\CurrentControlSet\Control" >nul 2>&1
if errorlevel 1 (
    set "EXIT_CODE=5"
    set "REASON=BAD_OS"
    goto finish
)
"%REGEXE%" query "HKLM\SYSTEM\CurrentControlSet\Control\MiniNT" >nul 2>&1
if not errorlevel 1 (
    set "EXIT_CODE=5"
    set "REASON=WINPE_REFUSED"
    goto finish
)

REM --- Guard 4: Locate G7WIFI.EXE and optional disposable.nt6 marker ---
set "SCRIPT_DIR=%~dp0"
set "G7WIFI_DIR="
if "%G7WIFI_DIR_ARG%"=="" goto find_g7wifi_default
if exist "%G7WIFI_DIR_ARG%\G7WIFI.EXE" set "G7WIFI_DIR=%G7WIFI_DIR_ARG%"
goto check_g7wifi_found

:find_g7wifi_default
if exist "%SCRIPT_DIR%G7WIFI.EXE" set "G7WIFI_DIR=%SCRIPT_DIR%"
if "%G7WIFI_DIR%"=="" if exist "%SCRIPT_DIR%G7LAB\G7WIFI.EXE" set "G7WIFI_DIR=%SCRIPT_DIR%G7LAB"
if "%G7WIFI_DIR%"=="" if exist "C:\Glass7\G7LAB\G7WIFI.EXE" set "G7WIFI_DIR=C:\Glass7\G7LAB"

:check_g7wifi_found
if "%G7WIFI_DIR%"=="" (
    set "EXIT_CODE=6"
    set "REASON=MISSING_G7WIFI"
    goto finish
)

if not "%OPT_REQ_DISP%"=="1" goto disp_checked
set "DISP_OK=0"
if exist "%SCRIPT_DIR%disposable.nt6" set "DISP_OK=1"
if exist "%G7WIFI_DIR%\disposable.nt6" set "DISP_OK=1"
if not "%DISP_OK%"=="1" (
    set "EXIT_CODE=6"
    set "REASON=MISSING_MARKER"
    goto finish
)
:disp_checked

REM --- Initial read-only probe before any recovery action ---
call :get_now_sec
set "START_SEC=%NOW_SEC%"
call :probe_status
call :query_svc Dhcp
set "DHCP_SVC_STATE=%SVC_STATE%"
if "%OPT_COM1%"=="1" call :emit_com1 "[G7LAB] net_start mode=%MODE_NAME% bridge=%ST_BRIDGE% wifi=%ST_WIFI% dhcp=%ST_DHCP_VERDICT%"

call :is_ready
if "%READY_NOW%"=="1" goto initial_ready
if "%OPT_STATUS_ONLY%"=="1" goto fail_current
goto recover_loop

:initial_ready
set "READY=1"
set "EXIT_CODE=0"
set "REASON=LEASED_INITIAL"
if "%OPT_STATUS_ONLY%"=="1" set "REASON=STATUS_LEASED"
goto finish

REM --- Bounded, verdict-driven recovery loop (--opt-in-dhcp only) ---
:recover_loop
call :update_elapsed
set /a "LOOP_ITER+=1"

if "%ST_VALID%"=="1" goto eval_bridge
if %PROBE_FAIL_CNT% GEQ 1 goto fail_current
if %ELAPSED_S% GEQ %MAX_SECONDS% goto fail_current
if %LOOP_ITER% GEQ %MAX_LOOPS% goto fail_current
set /a "PROBE_FAIL_CNT+=1"
set "NEXT_WAIT=2"
goto wait_reprobe_loop

:eval_bridge
if "%ST_BRIDGE%"=="UNAVAILABLE" goto fail_current
if "%ST_BRIDGE%"=="ACCESS_DENIED" goto fail_current
if "%ST_BRIDGE%"=="NO_DRIVER" goto eval_no_driver
if "%ST_BRIDGE%"=="OK" goto eval_wifi
if %BRIDGE_RETRY_CNT% GEQ 2 goto fail_current
if %ELAPSED_S% GEQ %MAX_SECONDS% goto fail_current
if %LOOP_ITER% GEQ %MAX_LOOPS% goto fail_current
set /a "BRIDGE_RETRY_CNT+=1"
set "NEXT_WAIT=3"
goto wait_reprobe_loop

:eval_no_driver
if "%OPT_REQ_BRIDGE%"=="1" goto fail_current
goto eval_dhcp

:eval_wifi
if "%ST_WIFI%"=="OFFLINE" goto fail_current
if "%ST_WIFI%"=="DISCONNECTED" goto fail_current
if "%ST_WIFI%"=="LINK_LOST" goto fail_current
if "%ST_WIFI%"=="CONNECTED" goto eval_wifi_conn
if "%ST_WIFI%"=="JOINING" goto wait_wifi_transient
if "%ST_WIFI%"=="SCANNING" goto wait_wifi_transient
if %WIFI_RETRY_CNT% GEQ 2 goto fail_current
if %ELAPSED_S% GEQ %MAX_SECONDS% goto fail_current
if %LOOP_ITER% GEQ %MAX_LOOPS% goto fail_current
set /a "WIFI_RETRY_CNT+=1"
set "NEXT_WAIT=3"
goto wait_reprobe_loop

:wait_wifi_transient
if %ELAPSED_S% GEQ %MAX_SECONDS% goto fail_current
if %LOOP_ITER% GEQ %MAX_LOOPS% goto fail_current
set "NEXT_WAIT=4"
goto wait_reprobe_loop

:eval_wifi_conn
if not "%ST_WIFI_CONN%"=="1" goto fail_current

:eval_dhcp
if "%ST_DHCP_VERDICT%"=="STATIC" if "%ST_DHCP_ENABLED%"=="0" goto fail_current
if "%ST_DHCP_VERDICT%"=="NO_LEASE" if "%ST_DHCP_ENABLED%"=="0" goto fail_current
if "%ST_DHCP_VERDICT%"=="APIPA" if "%ST_DHCP_ENABLED%"=="0" goto fail_current

if %ELAPSED_S% GEQ %MAX_SECONDS% goto fail_current
if %LOOP_ITER% GEQ %MAX_LOOPS% goto fail_current

if "%ST_DHCP_VERDICT%"=="NO_ADAPTER" goto handle_pnp_settle
if "%ST_DHCP_VERDICT%"=="LINK_DOWN" goto handle_pnp_settle
if "%ST_DHCP_VERDICT%"=="UNAVAILABLE" goto handle_dhcp_unavail
goto handle_lease_recovery

:handle_pnp_settle
call :ensure_services
if "%SVC_ACTION_TAKEN%"=="1" goto post_svc_reprobe
set "NEXT_WAIT=4"
goto wait_reprobe_loop

:handle_dhcp_unavail
call :ensure_nsi_only
if "%SVC_ACTION_TAKEN%"=="1" goto post_svc_reprobe
if %UNAVAIL_RETRY_CNT% GEQ 1 goto fail_current
set /a "UNAVAIL_RETRY_CNT+=1"
set "NEXT_WAIT=3"
goto wait_reprobe_loop

:handle_lease_recovery
call :ensure_services
if "%SVC_ACTION_TAKEN%"=="1" goto post_svc_reprobe
if "%DHCP_SVC_STATE%"=="START_PENDING" goto post_svc_reprobe

if "%ST_DHCP_VERDICT%"=="NO_LEASE" if "%NO_LEASE_GRACE_DONE%"=="0" if "%RENEWALS%"=="0" (
    set "NO_LEASE_GRACE_DONE=1"
    set "NEXT_WAIT=3"
    goto wait_reprobe_loop
)

if %RENEWALS% GEQ %MAX_ATTEMPTS% goto check_final_settle
if "%NEED_BACKOFF%"=="1" goto do_renew_backoff

set /a "RENEWALS+=1"
set "ACT_OP=renew"
if %RENEWALS% GEQ 2 if "%ST_DHCP_STATIC%"=="0" if "%ST_DHCP_LEASED%"=="0" set "ACT_OP=release_renew"
if "%OPT_COM1%"=="1" call :emit_com1 "[G7LAB] net_action attempt=%RENEWALS% op=%ACT_OP%"

if "%ACT_OP%"=="release_renew" goto run_release_renew
"%IPCONFIGEXE%" /renew >nul 2>&1
goto after_ipconfig

:run_release_renew
set /a "RELEASES+=1"
"%IPCONFIGEXE%" /release >nul 2>&1
call :wait_sec 2
"%IPCONFIGEXE%" /renew >nul 2>&1

:after_ipconfig
set /a "EST_ELAPSED_S+=1"
call :update_elapsed
call :probe_status
call :is_ready
if "%READY_NOW%"=="1" goto recovered_ready
set "NEED_BACKOFF=1"
goto recover_loop

:do_renew_backoff
set "NEED_BACKOFF=0"
set "NEXT_WAIT=3"
if "%RENEWALS%"=="2" set "NEXT_WAIT=5"
if %RENEWALS% GEQ 3 set "NEXT_WAIT=7"
goto wait_reprobe_loop

:post_svc_reprobe
call :wait_sec 3
call :query_svc Dhcp
set "DHCP_SVC_STATE=%SVC_STATE%"
call :probe_status
call :is_ready
if "%READY_NOW%"=="1" goto recovered_ready
goto recover_loop

:wait_reprobe_loop
call :wait_sec %NEXT_WAIT%
call :probe_status
call :is_ready
if "%READY_NOW%"=="1" goto recovered_ready
goto recover_loop

:check_final_settle
if "%FINAL_SETTLE_DONE%"=="1" goto fail_current
if %ELAPSED_S% GEQ %MAX_SECONDS% goto fail_current
set "FINAL_SETTLE_DONE=1"
call :wait_sec 3
call :probe_status
call :is_ready
if "%READY_NOW%"=="1" goto recovered_ready
goto fail_current

:recovered_ready
set "READY=1"
set "EXIT_CODE=0"
set "REASON=LEASED_AFTER_WAIT"
if %RENEWALS% GTR 0 set "REASON=LEASED_RECOVERED"
if %SVC_STARTS% GTR 0 set "REASON=LEASED_RECOVERED"
goto finish

:fail_current
call :classify_failure
goto finish

:err_bad_args
set "OPT_COM1=0"
set "EXIT_CODE=2"
set "REASON=BAD_ARGS"
goto finish

:err_missing_tool
set "EXIT_CODE=4"
set "REASON=MISSING_INBOX_TOOL"
goto finish

:finish
if not "%START_SEC%"=="" call :update_elapsed
if defined SCEXE if exist "%SCEXE%" if "%EXIT_CODE%"=="0" (
    call :query_svc Dhcp
    call :store_dhcp_svc
)
echo G7NET_TOOL=NETWORK_READY
echo G7NET_MODE=%MODE_NAME%
echo G7NET_READY=%READY%
echo G7NET_CODE=%EXIT_CODE%
echo G7NET_REASON=%REASON%
echo G7NET_OS=%WIN_VER%
echo G7NET_BRIDGE=%ST_BRIDGE%
echo G7NET_WIFI=%ST_WIFI%
echo G7NET_WIFI_CONNECTED=%ST_WIFI_CONN%
echo G7NET_DHCP_VERDICT=%ST_DHCP_VERDICT%
echo G7NET_DHCP_ADAPTERS=%ST_DHCP_ADAPTERS%
echo G7NET_DHCP_LINK_UP=%ST_DHCP_LINK_UP%
echo G7NET_DHCP_ENABLED=%ST_DHCP_ENABLED%
echo G7NET_DHCP_LEASED=%ST_DHCP_LEASED%
echo G7NET_DHCP_STATIC=%ST_DHCP_STATIC%
echo G7NET_DHCP_APIPA=%ST_DHCP_APIPA%
echo G7NET_DHCP_GATEWAY=%ST_DHCP_GW%
echo G7NET_DHCP_DNS=%ST_DHCP_DNS%
echo G7NET_DHCP_SVC=%DHCP_SVC_STATE%
echo G7NET_PROBES=%PROBES%
echo G7NET_RENEWALS=%RENEWALS%
echo G7NET_RELEASES=%RELEASES%
echo G7NET_SVC_STARTS=%SVC_STARTS%
echo G7NET_ELAPSED_S=%ELAPSED_S%
if "%OPT_COM1%"=="1" call :emit_com1 "[G7LAB] net_done ready=%READY% code=%EXIT_CODE% reason=%REASON% bridge=%ST_BRIDGE% wifi=%ST_WIFI% dhcp=%ST_DHCP_VERDICT% probes=%PROBES% renewals=%RENEWALS% elapsed_s=%ELAPSED_S%"
exit /b %EXIT_CODE%

:store_dhcp_svc
set "DHCP_SVC_STATE=%SVC_STATE%"
exit /b 0

REM ==========================================================================
REM Subroutines
REM ==========================================================================

:probe_status
set /a "PROBES+=1"
set "ST_VALID=0"
for %%K in (ST_MODE ST_BRIDGE ST_WIFI ST_WIFI_CONN ST_DHCP_VERDICT ST_DHCP_ADAPTERS ST_DHCP_LINK_UP ST_DHCP_ENABLED ST_DHCP_LEASED ST_DHCP_STATIC ST_DHCP_APIPA ST_DHCP_GW ST_DHCP_DNS) do set "%%K="
pushd "%G7WIFI_DIR%" >nul 2>&1 || goto probe_status_invalid
for /f "tokens=1,2 delims==" %%A in ('.\G7WIFI.EXE /status 2^>nul') do call :record_kv "%%A" "%%B"
popd
if not "%ST_MODE%"=="STATUS" goto probe_status_invalid
for %%K in (ST_BRIDGE ST_WIFI ST_WIFI_CONN ST_DHCP_VERDICT ST_DHCP_ADAPTERS ST_DHCP_LINK_UP ST_DHCP_ENABLED ST_DHCP_LEASED ST_DHCP_STATIC ST_DHCP_APIPA ST_DHCP_GW ST_DHCP_DNS) do if not defined %%K goto probe_status_invalid
set "ST_VALID=1"
exit /b 0

:probe_status_invalid
set "ST_VALID=0"
set "ST_BRIDGE=UNKNOWN"
set "ST_WIFI=UNKNOWN"
set "ST_WIFI_CONN=0"
set "ST_DHCP_VERDICT=UNKNOWN"
for %%K in (ST_DHCP_ADAPTERS ST_DHCP_LINK_UP ST_DHCP_ENABLED ST_DHCP_LEASED ST_DHCP_STATIC ST_DHCP_APIPA ST_DHCP_GW ST_DHCP_DNS) do set "%%K=0"
exit /b 1

:record_kv
set "RK_K=%~1"
set "RK_V=%~2"
if "%RK_K%"=="G7WIFI_MODE" if "%RK_V%"=="STATUS" set "ST_MODE=STATUS"
if "%RK_K%"=="BRIDGE_STATE" for %%V in (OK NO_DRIVER IN_USE ACCESS_DENIED UNAVAILABLE IO_ERROR) do if "%RK_V%"=="%%V" set "ST_BRIDGE=%%V"
if "%RK_K%"=="WIFI_STATE" for %%V in (CONNECTED JOINING SCANNING DISCONNECTED LINK_LOST OFFLINE TIMEOUT ERROR) do if "%RK_V%"=="%%V" set "ST_WIFI=%%V"
if "%RK_K%"=="WIFI_CONNECTED" for %%V in (0 1) do if "%RK_V%"=="%%V" set "ST_WIFI_CONN=%%V"
if "%RK_K%"=="DHCP_VERDICT" for %%V in (LEASED STATIC APIPA NO_LEASE LINK_DOWN NO_ADAPTER UNAVAILABLE) do if "%RK_V%"=="%%V" set "ST_DHCP_VERDICT=%%V"
if "%RK_K%"=="DHCP_GATEWAY" for %%V in (0 1) do if "%RK_V%"=="%%V" set "ST_DHCP_GW=%%V"
if "%RK_K%"=="DHCP_DNS" for %%V in (0 1) do if "%RK_V%"=="%%V" set "ST_DHCP_DNS=%%V"
if "%RK_K%"=="DHCP_ADAPTERS" call :set_uint_field ST_DHCP_ADAPTERS "%RK_V%"
if "%RK_K%"=="DHCP_LINK_UP" call :set_uint_field ST_DHCP_LINK_UP "%RK_V%"
if "%RK_K%"=="DHCP_ENABLED" call :set_uint_field ST_DHCP_ENABLED "%RK_V%"
if "%RK_K%"=="DHCP_LEASED" call :set_uint_field ST_DHCP_LEASED "%RK_V%"
if "%RK_K%"=="DHCP_STATIC" call :set_uint_field ST_DHCP_STATIC "%RK_V%"
if "%RK_K%"=="DHCP_APIPA" call :set_uint_field ST_DHCP_APIPA "%RK_V%"
exit /b 0

:set_uint_field
call :parse_uint "%~2"
if not errorlevel 1 set "%~1=%PU_NUM%"
exit /b 0

:is_ready
set "READY_NOW=0"
if not "%ST_VALID%"=="1" exit /b 0
if "%OPT_REQ_BRIDGE%"=="1" if not "%ST_BRIDGE%"=="OK" exit /b 0
if "%ST_BRIDGE%"=="OK" goto is_ready_check_wifi
if not "%ST_BRIDGE%"=="NO_DRIVER" exit /b 0
goto is_ready_check_dhcp

:is_ready_check_wifi
if not "%ST_WIFI%"=="CONNECTED" exit /b 0
if not "%ST_WIFI_CONN%"=="1" exit /b 0

:is_ready_check_dhcp
if not "%ST_DHCP_VERDICT%"=="LEASED" exit /b 0
if %ST_DHCP_LEASED% LSS 1 exit /b 0
if %ST_DHCP_LINK_UP% LSS 1 exit /b 0
if %ST_DHCP_ENABLED% LSS 1 exit /b 0
set "READY_NOW=1"
exit /b 0

:classify_failure
set "READY=0"
if not "%ST_VALID%"=="1" goto cf_probe_failed
if "%ST_BRIDGE%"=="UNAVAILABLE" goto cf_radio_unavail
if "%ST_BRIDGE%"=="ACCESS_DENIED" goto cf_access_denied
if "%ST_BRIDGE%"=="NO_DRIVER" if "%OPT_REQ_BRIDGE%"=="1" goto cf_bridge_no_drv
if "%ST_BRIDGE%"=="IN_USE" goto cf_bridge_in_use
if "%ST_BRIDGE%"=="IO_ERROR" goto cf_bridge_io
if "%ST_BRIDGE%"=="OK" goto classify_wifi_fail
goto classify_dhcp_fail

:classify_wifi_fail
if "%ST_WIFI%"=="OFFLINE" goto cf_radio_offline
if "%ST_WIFI%"=="DISCONNECTED" goto cf_wifi_disconn
if "%ST_WIFI%"=="LINK_LOST" goto cf_wifi_disconn
if "%ST_WIFI%"=="JOINING" goto cf_wifi_transient
if "%ST_WIFI%"=="SCANNING" goto cf_wifi_transient
if "%ST_WIFI%"=="TIMEOUT" goto cf_wifi_err
if "%ST_WIFI%"=="ERROR" goto cf_wifi_err
if not "%ST_WIFI_CONN%"=="1" goto cf_wifi_disconn

:classify_dhcp_fail
if "%ST_DHCP_VERDICT%"=="STATIC" if "%ST_DHCP_ENABLED%"=="0" goto cf_static_only
if "%ST_DHCP_VERDICT%"=="NO_ADAPTER" goto cf_no_adapter
if "%ST_DHCP_VERDICT%"=="LINK_DOWN" goto cf_link_down
if "%ST_DHCP_VERDICT%"=="APIPA" if "%ST_DHCP_ENABLED%"=="0" goto cf_dhcp_disabled
if "%ST_DHCP_VERDICT%"=="APIPA" goto cf_apipa
if "%ST_DHCP_VERDICT%"=="UNAVAILABLE" goto cf_dhcp_unavail
if "%ST_DHCP_ENABLED%"=="0" goto cf_dhcp_disabled
set "EXIT_CODE=17"
set "REASON=NO_LEASE"
exit /b 0

:cf_probe_failed
set "EXIT_CODE=7"
set "REASON=PROBE_FAILED"
exit /b 0
:cf_radio_unavail
set "EXIT_CODE=10"
set "REASON=RADIO_UNAVAILABLE"
exit /b 0
:cf_access_denied
set "EXIT_CODE=3"
set "REASON=ACCESS_DENIED"
exit /b 0
:cf_bridge_no_drv
set "EXIT_CODE=11"
set "REASON=BRIDGE_NO_DRIVER"
exit /b 0
:cf_bridge_in_use
set "EXIT_CODE=11"
set "REASON=BRIDGE_IN_USE"
exit /b 0
:cf_bridge_io
set "EXIT_CODE=11"
set "REASON=BRIDGE_IO_ERROR"
exit /b 0
:cf_radio_offline
set "EXIT_CODE=12"
set "REASON=RADIO_OFFLINE"
exit /b 0
:cf_wifi_disconn
set "EXIT_CODE=12"
set "REASON=WIFI_NOT_CONNECTED"
exit /b 0
:cf_wifi_transient
set "EXIT_CODE=12"
set "REASON=WIFI_TRANSIENT_TIMEOUT"
exit /b 0
:cf_wifi_err
set "EXIT_CODE=12"
set "REASON=WIFI_STATUS_ERROR"
exit /b 0
:cf_static_only
set "EXIT_CODE=14"
set "REASON=STATIC_ONLY"
exit /b 0
:cf_dhcp_disabled
set "EXIT_CODE=14"
set "REASON=DHCP_DISABLED"
exit /b 0
:cf_no_adapter
set "EXIT_CODE=15"
set "REASON=NO_ADAPTER"
exit /b 0
:cf_link_down
set "EXIT_CODE=16"
set "REASON=LINK_DOWN"
exit /b 0
:cf_apipa
set "EXIT_CODE=18"
set "REASON=APIPA"
exit /b 0
:cf_dhcp_unavail
set "EXIT_CODE=19"
set "REASON=DHCP_API_UNAVAILABLE"
exit /b 0

:query_svc
set "SVC_STATE=UNKNOWN"
set "QS_NAME=%~1"
if "%QS_NAME%"=="" exit /b 0
pushd "%SYS_BIN%" >nul 2>&1 || exit /b 0
for /f "tokens=2 delims=:" %%A in ('sc.exe query %QS_NAME% 2^>nul ^| findstr.exe /C:"RUNNING" /C:"STOPPED" /C:"START_PENDING" /C:"STOP_PENDING" /C:"PAUSED"') do call :parse_svc_tokens "%%A"
popd
exit /b 0

:parse_svc_tokens
for /f "tokens=1,2" %%X in ("%~1") do (
    if "%%X"=="4" set "SVC_STATE=RUNNING"
    if "%%X"=="1" set "SVC_STATE=STOPPED"
    if "%%X"=="2" set "SVC_STATE=START_PENDING"
    if "%%X"=="3" set "SVC_STATE=STOP_PENDING"
    if "%%X"=="7" set "SVC_STATE=PAUSED"
    for %%S in (RUNNING STOPPED START_PENDING STOP_PENDING PAUSED) do if /I "%%Y"=="%%S" set "SVC_STATE=%%S"
)
exit /b 0

:ensure_nsi_only
set "SVC_ACTION_TAKEN=0"
if "%NSI_START_TRIED%"=="1" exit /b 0
call :query_svc nsi
if not "%SVC_STATE%"=="STOPPED" exit /b 0
set "NSI_START_TRIED=1"
set /a "SVC_STARTS+=1"
set "SVC_ACTION_TAKEN=1"
if "%OPT_COM1%"=="1" call :emit_com1 "[G7LAB] net_action attempt=%SVC_STARTS% op=start_nsi"
"%SCEXE%" start nsi >nul 2>&1
exit /b 0

:ensure_services
set "SVC_ACTION_TAKEN=0"
call :ensure_nsi_only
if "%SVC_ACTION_TAKEN%"=="1" exit /b 0
call :query_svc Dhcp
set "DHCP_SVC_STATE=%SVC_STATE%"
if "%DHCP_START_TRIED%"=="1" exit /b 0
if not "%DHCP_SVC_STATE%"=="STOPPED" exit /b 0
set "DHCP_START_TRIED=1"
set /a "SVC_STARTS+=1"
set "SVC_ACTION_TAKEN=1"
if "%OPT_COM1%"=="1" call :emit_com1 "[G7LAB] net_action attempt=%SVC_STARTS% op=start_dhcp"
"%SCEXE%" start Dhcp >nul 2>&1
exit /b 0

:wait_sec
set "WS_REQ=%~1"
call :update_elapsed
set /a "WS_REM=%MAX_SECONDS% - %ELAPSED_S%"
if %WS_REM% LEQ 0 exit /b 0
set "WS_DO=%WS_REQ%"
if %WS_DO% GTR %WS_REM% set "WS_DO=%WS_REM%"
if %WS_DO% LSS 1 exit /b 0
set /a "WS_PING=%WS_DO% + 1"
"%PINGEXE%" -n %WS_PING% 127.0.0.1 >nul 2>&1
set /a "EST_ELAPSED_S+=%WS_DO%"
call :update_elapsed
exit /b 0

:get_now_sec
set "NOW_SEC="
set "T_H="
set "T_M="
set "T_S="
set "T_RAW=%TIME: =0%"
for /f "tokens=1-3 delims=:.,-" %%a in ("%T_RAW%") do (
    set "T_H=%%a"
    set "T_M=%%b"
    set "T_S=%%c"
)
call :parse_uint "%T_H%"
if errorlevel 1 exit /b 1
if %PU_NUM% GTR 23 exit /b 1
set "NS_H=%PU_NUM%"
call :parse_uint "%T_M%"
if errorlevel 1 exit /b 1
if %PU_NUM% GTR 59 exit /b 1
set "NS_M=%PU_NUM%"
call :parse_uint "%T_S%"
if errorlevel 1 exit /b 1
if %PU_NUM% GTR 59 exit /b 1
set "NS_S=%PU_NUM%"
set /a "NOW_SEC=(%NS_H% * 3600) + (%NS_M% * 60) + %NS_S%"
exit /b 0

:update_elapsed
call :get_now_sec
if "%START_SEC%"=="" goto ue_use_est
if "%NOW_SEC%"=="" goto ue_use_est
set /a "UE_DELTA=%NOW_SEC% - %START_SEC%"
if %UE_DELTA% LSS 0 set /a "UE_DELTA+=86400"
if %UE_DELTA% GTR 43200 goto ue_reanchor
if %UE_DELTA% GTR %ELAPSED_S% set "ELAPSED_S=%UE_DELTA%"
if %EST_ELAPSED_S% GTR %ELAPSED_S% set "ELAPSED_S=%EST_ELAPSED_S%"
exit /b 0

:ue_reanchor
set /a "START_SEC=%NOW_SEC% - %EST_ELAPSED_S%"
if %START_SEC% LSS 0 set /a "START_SEC+=86400"
:ue_use_est
if %EST_ELAPSED_S% GTR %ELAPSED_S% set "ELAPSED_S=%EST_ELAPSED_S%"
exit /b 0

:parse_uint
set "PU_NUM="
set "PU_RAW=%~1"
if "%PU_RAW%"=="" exit /b 1
set "PU_SCAN=%PU_RAW%"
set "PU_LEN=0"
:pu_loop
if "%PU_SCAN%"=="" goto pu_strip_zero
set "PU_CH=%PU_SCAN:~0,1%"
set "PU_D=0"
for %%D in (0 1 2 3 4 5 6 7 8 9) do if "%PU_CH%"=="%%D" set "PU_D=1"
if not "%PU_D%"=="1" exit /b 1
set /a "PU_LEN+=1"
if %PU_LEN% GTR 6 exit /b 1
set "PU_SCAN=%PU_SCAN:~1%"
goto pu_loop
:pu_strip_zero
if "%PU_RAW%"=="0" goto pu_done_strip
if "%PU_RAW:~0,1%"=="0" (
    set "PU_RAW=%PU_RAW:~1%"
    goto pu_strip_zero
)
:pu_done_strip
set /a "PU_NUM=%PU_RAW%" 2>nul
if "%PU_NUM%"=="" exit /b 1
exit /b 0

:emit_com1
2>nul (>\\.\COM1 echo %~1)
exit /b 0

:usage
echo Usage: %~nx0 --opt-in-dhcp [--max-seconds ^<10..240^>] [--max-attempts ^<1..6^>] [--require-bridge] [--require-disposable] [--com1] [--g7wifi-dir ^<dir^>]
echo        %~nx0 --status-only [--require-bridge] [--require-disposable] [--com1] [--g7wifi-dir ^<dir^>]
echo.
echo Bounded opt-in desktop DHCP readiness and recovery tool for disposable
echo Windows Vista SP2, 7 SP1, and 8.1 x64 guests on DHCP-only firmware.
echo Uses G7WIFI.EXE /status verdicts only; outputs no names or addresses.
exit /b 0
