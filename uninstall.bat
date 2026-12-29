@echo off
rem Unregister PB9GitBridge MSSCCI provider. Run as Administrator.
set "PROVROOT=HKLM\SOFTWARE\WOW6432Node\SourceCodeControlProvider"
set "KEY=HKLM\SOFTWARE\WOW6432Node\PB9GitBridge\PB9 Git Bridge"

reg delete "%PROVROOT%\InstalledSCCProviders" /v "PB9 Git Bridge" /f
reg delete "HKLM\SOFTWARE\WOW6432Node\PB9GitBridge" /f

echo === InstalledSCCProviders ===
reg query "%PROVROOT%\InstalledSCCProviders"
pause
