@echo off
rem Rebuild PB Git Bridge (32-bit MSSCCI provider + auto sync helper + ORCA importer)
set "GCC=%~dp0tools\mingw32\bin\i686-w64-mingw32-gcc.exe"
set "SRC=%~dp0src"
set "OUT=%~dp0"
set "DEP=E:\PBGitBridge"

"%GCC%" -shared -O2 -Wall -o "%OUT%PBGitBridge.dll" "%SRC%\pbgitbridge.c" -lkernel32 -luser32 -lgdi32 -lcomctl32 -ladvapi32
if errorlevel 1 exit /b 1
"%GCC%" -O2 -Wall -o "%OUT%pbgit_import.exe" "%SRC%\pbgit_import.c"
if errorlevel 1 exit /b 1
"%GCC%" -O2 -Wall -o "%OUT%PBGitSync.exe" "%SRC%\pbgit_sync.c" -luser32 -ladvapi32
if errorlevel 1 exit /b 1

echo Built: PBGitBridge.dll, PBGitSync.exe, pbgit_import.exe
if exist "%DEP%\" (
  copy /Y "%OUT%PBGitBridge.dll"   "%DEP%\PBGitBridge.dll" >nul
  copy /Y "%OUT%PBGitSync.exe"     "%DEP%\PBGitSync.exe"   >nul
  copy /Y "%OUT%pbgit_import.exe"  "%DEP%\pbgit_import.exe" >nul
  echo Deployed to %DEP%
)
