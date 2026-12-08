@echo off
rem Builds VK-XPU.exe and then installer\Output\Setup.exe
rem Needs: MinGW-w64 / TDM-GCC 64-bit (g++, windres in PATH) and Inno Setup 6.
setlocal
call build.bat || exit /b 1

set ISCC=
if exist "%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe" set ISCC=%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe
if exist "%ProgramFiles%\Inno Setup 6\ISCC.exe" set ISCC=%ProgramFiles%\Inno Setup 6\ISCC.exe
if "%ISCC%"=="" (
  echo.
  echo Inno Setup 6 was not found. Install it from https://jrsoftware.org/isdl.php
  echo or open installer\VK-XPU.iss in the Inno Setup editor and press Compile.
  exit /b 1
)
"%ISCC%" installer\VK-XPU.iss || exit /b 1
echo.
echo Done: installer\Output\Setup.exe
