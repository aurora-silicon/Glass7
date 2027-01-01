@echo off
setlocal EnableExtensions DisableDelayedExpansion
if not exist C:\Glass7\G7LAB\disposable.nt6 exit /b 64
cd /d C:\Glass7\D3D || exit /b 65
echo G7D3D begin >\\.\COM1
rem A logon task can run while Winlogon still owns the visible desktop.
rem Wait for Explorer and for a successful mode query without switching.
set "attempt=0"
:ready
set /a attempt+=1 >nul
tasklist /fi "IMAGENAME eq explorer.exe" /nh | findstr /i /b "explorer.exe" >nul || goto wait
..\G7LAB\VBEGFX.EXE test 1280 800 32 /dryrun >ready.txt
if not errorlevel 1 goto ready_for_draw
findstr /x /c:"REASON=CDS_TEST_REJECTED" ready.txt >nul || goto failed
:wait
if %attempt% geq 18 goto failed
ping -n 3 127.0.0.1 >nul
goto ready
:failed
echo G7D3D desktop=0 >\\.\COM1
shutdown /r /t 4
exit /b 66
:ready_for_draw
echo G7D3D desktop=1 attempts=%attempt% >\\.\COM1
echo G7D3D probe=G7GLASS.EXE >\\.\COM1
G7GLASS.EXE >probe.txt 2>&1
echo G7D3D rc=%errorlevel% >\\.\COM1
findstr /b /l "G7GLASS" probe.txt >\\.\COM1
echo G7D3D probe=G7D3D.EXE >\\.\COM1
G7D3D.EXE >probe.txt 2>&1
echo G7D3D rc=%errorlevel% >\\.\COM1
findstr /b /l "wddm_detected= d3d9_system= d3d9_hal_ok= d3d9ex_ok= probe_tier= probe_complete=" probe.txt >\\.\COM1
echo G7D3D probe=G7D11.EXE >\\.\COM1
G7D11.EXE >probe.txt 2>&1
echo G7D3D rc=%errorlevel% >\\.\COM1
findstr /b /l "driver= pipeline_map_hr= window_ok= present_path= status=" probe.txt >\\.\COM1
echo G7D3D probe=SW/G7D3D.EXE >\\.\COM1
SW\G7D3D.EXE >probe.txt 2>&1
echo G7D3D rc=%errorlevel% >\\.\COM1
findstr /b /l "wddm_detected= d3d9_system= d3d9_applocal= d3d9_hw_capable= d3d9_sw_fallback= d3d9_ff_px_match= d3d9_shader_px_match= d3d9ex_px_match= d3d9_shader_ok= d3d9_hal_ok= d3d9ex_ok= d3d9_ff_present_hr= d3d9_shader_present_hr= d3d9ex_present_hr= probe_tier= probe_complete= probe_pass=" probe.txt >\\.\COM1
echo G7D3D end >\\.\COM1
shutdown /r /t 4
exit /b
