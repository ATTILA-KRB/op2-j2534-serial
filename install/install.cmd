@echo off
rem op2serial32 - install the J2534 DLL and register it for 32-bit hosts (FORScan, etc.)
rem Needs administrator rights (HKLM + Program Files). No driver is installed.
setlocal
net session >nul 2>&1 || (echo Run as administrator. & exit /b 1)
set "DEST=%ProgramFiles(x86)%\op2serial32"
if "%ProgramFiles(x86)%"=="" set "DEST=%ProgramFiles%\op2serial32"
set "KEY=HKLM\SOFTWARE\PassThruSupport.04.04\OpenPort 2.0 serial (op2serial32)"
mkdir "%DEST%" 2>nul
copy /y "%~dp0op2serial32.dll" "%DEST%\" >nul || (echo copy failed & exit /b 2)
copy /y "%~dp0j2534test.exe" "%DEST%\" >nul
reg add "%KEY%" /reg:32 /f /v Name /t REG_SZ /d "OpenPort 2.0 serial (op2serial32)" >nul
reg add "%KEY%" /reg:32 /f /v Vendor /t REG_SZ /d "Tactrix (op2serial32, usbser)" >nul
reg add "%KEY%" /reg:32 /f /v FunctionLibrary /t REG_SZ /d "%DEST%\op2serial32.dll" >nul
reg add "%KEY%" /reg:32 /f /v ConfigApplication /t REG_SZ /d "" >nul
reg add "%KEY%" /reg:32 /f /v Logging /t REG_DWORD /d 0 >nul
for %%P in (CAN ISO15765 ISO9141 ISO14230) do reg add "%KEY%" /reg:32 /f /v %%P /t REG_DWORD /d 1 >nul
for %%P in (J1850VPW J1850PWM SCI_A_ENGINE SCI_A_TRANS SCI_B_ENGINE SCI_B_TRANS) do reg add "%KEY%" /reg:32 /f /v %%P /t REG_DWORD /d 0 >nul
echo Installed to %DEST%
echo Registered under HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04
echo Logging is off. To enable: reg add "%KEY%" /reg:32 /f /v Logging /t REG_DWORD /d 1
echo Log file: %%LOCALAPPDATA%%\op2serial32\op2serial32.log
exit /b 0
