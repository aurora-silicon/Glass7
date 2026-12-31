@echo off
setlocal
cd /d C:\Glass7\G7LAB || exit /b 44
if not exist disposable.nt6 exit /b 45
echo [G7CON] BEGIN >\\.\COM1
G7CON.EXE
set "rc=%errorlevel%"
echo [G7CON] END rc=%rc% >\\.\COM1
shutdown.exe /r /t 2
exit /b %rc%
