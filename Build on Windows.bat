@echo off
cd /d "%~dp0"
set "MSYS=C:\msys64"
if not exist "%MSYS%\msys2_shell.cmd" (
  echo MSYS2 is not in C:\msys64. Install it from https://www.msys2.org and open this file again.
  pause
  exit /b 1
)
call "%MSYS%\msys2_shell.cmd" -clang64 -defterm -no-start -here -c "bash windows/build.sh"
pause
