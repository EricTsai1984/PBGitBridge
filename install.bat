@echo off
rem ============================================================
rem  Register PBGitBridge as a 32-bit MSSCCI provider for PB9/PB12.6
rem  (HKLM 64-bit native view, entity key must live under WOW6432Node).
rem  Must be run as Administrator.
rem  NOTE: the green installer install.bat next to setup_portable.py
rem  (HKCU + HKLM dual registration) is the preferred installer; this
rem  script is the manual HKLM fallback.
rem ============================================================
set "DLL=E:\PBGitBridge\PBGitBridge.dll"
set "PROVROOT=HKLM\SOFTWARE\WOW6432Node\SourceCodeControlProvider"
set "KEY=HKLM\SOFTWARE\WOW6432Node\PBGitBridge\PB Git Bridge"

if not exist "%DLL%" (
  echo DLL not found: %DLL%
  pause
  exit /b 1
)

reg add "%PROVROOT%\InstalledSCCProviders" /v "PB Git Bridge" /t REG_SZ /d "Software\PBGitBridge\PB Git Bridge" /f
reg add "%KEY%" /v "SCCServerName" /t REG_SZ /d "PB Git Bridge" /f
reg add "%KEY%" /v "SCCServerPath" /t REG_SZ /d "%DLL%" /f

echo === InstalledSCCProviders ===
reg query "%PROVROOT%\InstalledSCCProviders"
echo === Provider key ===
reg query "%KEY%"
echo.
echo Registered. Restart PowerBuilder to see "PB Git Bridge" in Source Control.
pause
