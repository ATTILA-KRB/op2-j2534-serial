@echo off
net session >nul 2>&1 || (echo Run as administrator. & exit /b 1)
reg delete "HKLM\SOFTWARE\PassThruSupport.04.04\OpenPort 2.0 serial (op2serial32)" /reg:32 /f >nul 2>&1
set "DEST=%ProgramFiles(x86)%\op2serial32"
if "%ProgramFiles(x86)%"=="" set "DEST=%ProgramFiles%\op2serial32"
rmdir /s /q "%DEST%" 2>nul
echo op2serial32 removed.
