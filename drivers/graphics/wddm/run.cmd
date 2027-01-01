@echo off
setlocal EnableExtensions DisableDelayedExpansion
if /i not "%~dp0"=="C:\Glass7\" exit /b 64
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" exit /b 64
cd /d C:\Glass7\G7LAB || exit /b 64
if not exist disposable.nt6 exit /b 65
ver | findstr /l /c:"6.0.6002" /c:"6.1.7601" /c:"6.2.9200" /c:"6.3.9600" >nul || exit /b 64
if exist wddm.done exit /b 65
if exist wddm.ready goto verify
if exist wddm.attempt exit /b 65
if not exist D:\g7w11.inf exit /b 65
bcdedit /enum {current} | findstr /i /r /c:"testsigning *Yes" >nul || exit /b 65
> wddm.attempt echo 1
certutil -dump D:\lab.cer >cert.txt 2>&1 || goto failed
set "fp="
for /f "tokens=1,* delims=:" %%A in ('findstr /i /c:"Cert Hash(sha1):" cert.txt') do set "fp=%%B"
if /i not "%fp: =%"=="@CERT@" goto failed
certutil -f -addstore Root D:\lab.cer >>cert.txt 2>&1 || goto failed
certutil -f -addstore TrustedPublisher D:\lab.cer >>cert.txt 2>&1 || goto failed
pnputil -i -a D:\g7w11.inf >pnp.txt 2>&1
set "rc=%errorlevel%"
echo G7W11 install=%rc% >\\.\COM1
if not "%rc%"=="0" if not "%rc%"=="3010" goto failed
copy /y D:\G7WDDM.EXE . >nul || goto failed
copy /y D:\D3DCHECK.EXE . >nul || goto failed
copy /y D:\G7D3D.EXE . >nul || goto failed
copy /y D:\G7GFX.EXE . >nul || goto failed
copy /y D:\G7GLASS.EXE . >nul || goto failed
if exist D:\G7D11.EXE copy /y D:\G7D11.EXE . >nul
> wddm.ready echo 1
rem Clean shutdown, then boot the installed lab copy with writes discarded.
shutdown.exe /s /t 2
exit /b
:verify
> wddm.done echo 1
echo G7W11 begin >\\.\COM1
sc.exe query G7W11 >svc.txt
findstr /c:"STATE" svc.txt >\\.\COM1
G7WDDM.EXE >kmt.txt
set "rc=%errorlevel%"
type kmt.txt >\\.\COM1
set "attempt=0"
:wait
set /a attempt+=1 >nul
tasklist /fi "IMAGENAME eq explorer.exe" /nh | findstr /i /b "explorer.exe" >nul && goto draw
if %attempt% geq 12 goto no_shell
ping -n 2 127.0.0.1 >nul
goto wait
:no_shell
echo G7W11 shell=0 >\\.\COM1
goto end
:draw
echo G7W11 shell=1 >\\.\COM1
set "dwm_umd=0"
tasklist /fi "IMAGENAME eq dwm.exe" /m g7umd.dll /nh 2>nul | findstr /i "dwm.exe" >nul && set "dwm_umd=1"
set "dwm_warp=0"
tasklist /fi "IMAGENAME eq dwm.exe" /m d3d10warp.dll /nh 2>nul | findstr /i "dwm.exe" >nul && set "dwm_warp=1"
echo G7W11 dwm_umd=%dwm_umd% dwm_warp=%dwm_warp% >\\.\COM1
set "gfx_hold=2200"
ver | findstr /l /c:"6.2.9200" /c:"6.3.9600" >nul && set "gfx_hold=0"
G7GFX.EXE surface /hold:%gfx_hold% >screen.txt 2>&1
findstr /b /l "LIVE_ READBACK_ RESTORED= RESULT= REASON=" screen.txt >\\.\COM1
D3DCHECK.EXE --timeout:15000 >d3dcheck.txt 2>&1
rem Drain the COM1 bridge in ~500-byte bursts when D3DCHECK finishes rapidly.
findstr /b /l /c:"D3DCHECK begin " /c:"D3DCHECK env " /c:"D3DCHECK dwm_display " /c:"D3DCHECK kmt " /c:"D3DCHECK dwm_device " /c:"D3DCHECK d3d10_1 " /c:"D3DCHECK d3d11 " d3dcheck.txt >\\.\COM1
ping -n 2 127.0.0.1 >nul
findstr /b /l /c:"D3DCHECK dxgi " /c:"D3DCHECK wnd " /c:"D3DCHECK theme " /c:"D3DCHECK dwm " /c:"D3DCHECK dwm_col " /c:"D3DCHECK glass " d3dcheck.txt >\\.\COM1
ping -n 2 127.0.0.1 >nul
findstr /b /l /c:"D3DCHECK d3d9_dll " /c:"D3DCHECK d3d9_id " /c:"D3DCHECK d3d9_drv " /c:"D3DCHECK d3d9_caps " /c:"D3DCHECK d3d9_limits " /c:"D3DCHECK d3d9_dev " d3dcheck.txt >\\.\COM1
ping -n 2 127.0.0.1 >nul
findstr /b /l /c:"D3DCHECK d3d9_draw " /c:"D3DCHECK d3d9_rb " /c:"D3DCHECK d3d9_px " /c:"D3DCHECK d3d9_native " /c:"D3DCHECK d3d9ex_id " /c:"D3DCHECK d3d9ex_dev " d3dcheck.txt >\\.\COM1
ping -n 2 127.0.0.1 >nul
findstr /b /l /c:"D3DCHECK d3d9ex_draw " /c:"D3DCHECK d3d9ex_rb " /c:"D3DCHECK d3d9ex_px " /c:"D3DCHECK d3d9ex_native " /c:"D3DCHECK multi_ff " /c:"D3DCHECK multi_ps " /c:"D3DCHECK eight_ff " d3dcheck.txt >\\.\COM1
ping -n 2 127.0.0.1 >nul
findstr /b /l /c:"D3DCHECK eight_ps " /c:"D3DCHECK packed " /c:"D3DCHECK stretch " /c:"D3DCHECK grid " /c:"D3DCHECK fl91_caps " /c:"D3DCHECK fl91_fmts " /c:"D3DCHECK dwm_post " /c:"D3DCHECK summary " /c:"D3DCHECK end " d3dcheck.txt >\\.\COM1
ping -n 2 127.0.0.1 >nul
G7D3D.EXE --require-system-d3d9 --require-wddm >graphics.txt 2>&1
rem Drain the physical COM1 bridge between bursts. A single extended
rem graphics report can drop the final 9Ex results and completion marker.
findstr /b /l "wddm_ver= wddm_detected= d3dkmt_umd_dx9= d3d9_system= d3d9_caps_hr= d3d9_dev_ d3d9_hal_dev_ok= d3d9_ff_ d3d9_vdecl_hr= d3d9_vs_hr= d3d9_ps_hr= d3d9_shader_ d3d9_linear_" graphics.txt >\\.\COM1
ping -n 2 127.0.0.1 >nul
findstr /b /l "d3d9_depth_ d3d9_hal_ok= d3d9ex_obj_hr= d3d9ex_luid_ok= d3d9ex_luid_match_kmt= d3d9ex_dev_ d3d9ex_draw_hr= d3d9ex_readback_hr= d3d9ex_px_match= d3d9ex_present_hr= d3d9ex_ok= d3d9_sw_fallback= dwm_composed= aero_glass_ok= probe_complete=" graphics.txt >\\.\COM1
G7GLASS.EXE >glass.txt 2>&1
findstr /b /l "G7GLASS" glass.txt >\\.\COM1
:end
echo G7W11 end kmt_exit=%rc% >\\.\COM1
shutdown.exe /r /t 4
exit /b
:failed
echo G7W11 install_failed >\\.\COM1
shutdown.exe /s /t 2
exit /b 1
