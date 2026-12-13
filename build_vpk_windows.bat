@echo off
setlocal
rem Rayman 3 Vita: makes your VPK from YOUR Rayman 3 GameCube disc image.
rem Drag the disc image (.iso) onto this file, or run: build_vpk_windows.bat D:\games\rayman3.iso
rem It uses WSL (the Linux that comes with Windows 10 and 11). It works on its
rem own (downloaded from a release: it fetches the source into WSL) or from a
rem copy of the repository. The first run installs the tools (about 300 MB) and
rem takes 20-40 minutes; Rayman3Vita.vpk is written next to the disc image.
title Rayman 3 Vita - VPK builder
if "%~1"=="" (
  echo Drag your Rayman 3 GameCube disc image ^(.iso^) onto this file.
  goto end
)
if not exist "%~f1" (
  echo Can't find %1
  goto end
)
wsl.exe -e true >nul 2>nul
if errorlevel 1 goto nowsl
for /f "usebackq delims=" %%i in (`wsl.exe -e wslpath -a "%~f1"`) do set "ISO=%%i"
set "ART="
if not "%~2"=="" for /f "usebackq delims=" %%i in (`wsl.exe -e wslpath -a "%~f2"`) do set "ART=%%i"
if exist "%~dp0build_vpk_linux.sh" goto local
echo Getting the source code into WSL ^(~/rayman-3-vita^)...
wsl.exe --cd ~ -e bash -c "command -v git >/dev/null || { sudo apt-get update && sudo apt-get install -y git; }; if [ -d rayman-3-vita/.git ]; then git -C rayman-3-vita pull --ff-only; else git clone --depth 1 https://github.com/MEGAgameBoy/Rayman-3-Vita rayman-3-vita; fi"
if errorlevel 1 goto failed
if defined ART goto remoteart
wsl.exe --cd ~ -e bash rayman-3-vita/build_vpk_linux.sh "%ISO%"
goto built
:remoteart
wsl.exe --cd ~ -e bash rayman-3-vita/build_vpk_linux.sh "%ISO%" "%ART%"
goto built
:local
for /f "usebackq delims=" %%i in (`wsl.exe -e wslpath -a "%~dp0."`) do set "SRC=%%i"
if defined ART goto localart
wsl.exe -e bash "%SRC%/build_vpk_linux.sh" "%ISO%"
goto built
:localart
wsl.exe -e bash "%SRC%/build_vpk_linux.sh" "%ISO%" "%ART%"
:built
if errorlevel 1 goto failed
goto end
:failed
echo.
echo The build stopped with an error: the lines above say where.
goto end
:nowsl
echo WSL ^(Windows Subsystem for Linux^) is not set up on this PC yet. Once only:
echo   1. Open PowerShell as administrator and run:  wsl --install
echo   2. Restart the PC. Ubuntu opens by itself and asks for a user name and a
echo      password ^(remember the password: the builder asks for it once^).
echo   3. Drag the disc image onto this file again.
:end
echo.
pause
