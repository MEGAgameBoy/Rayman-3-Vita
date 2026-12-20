@echo off
setlocal
rem Rayman 3 Vita: makes the game code file (r3v_code.bin) from YOUR Rayman 3
rem GameCube disc image, for the release VPK.
rem Drag the disc image (.iso) onto this file, or run: build_code_windows.bat D:\games\rayman3.iso
rem It compiles the game's code on your PC (with WSL, the Linux that comes with
rem Windows 10 and 11), which runs faster on the Vita than the translation the
rem release VPK does by itself. Copy r3v_code.bin, written next to the disc
rem image, to ux0:data/r3vita/ on the Vita. The first run installs the tools
rem (about 300 MB) and takes 20-40 minutes. The file is made from your game:
rem keep it to yourself.
title Rayman 3 Vita - game code file builder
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
if exist "%~dp0build_vpk_linux.sh" goto local
echo Getting the source code into WSL ^(~/rayman-3-vita^)...
wsl.exe --cd ~ -e bash -c "command -v git >/dev/null || { sudo apt-get update && sudo apt-get install -y git; }; if [ -d rayman-3-vita/.git ]; then git -C rayman-3-vita pull --ff-only; else git clone --depth 1 https://github.com/MEGAgameBoy/Rayman-3-Vita rayman-3-vita; fi"
if errorlevel 1 goto failed
wsl.exe --cd ~ -e bash rayman-3-vita/build_vpk_linux.sh --code "%ISO%"
goto built
:local
for /f "usebackq delims=" %%i in (`wsl.exe -e wslpath -a "%~dp0."`) do set "SRC=%%i"
wsl.exe -e bash "%SRC%/build_vpk_linux.sh" --code "%ISO%"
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
