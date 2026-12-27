@echo off
setlocal
rem Rayman 3 Vita: makes the game code file (r3v_code.bin) from YOUR Rayman 3
rem GameCube disc image, for the release VPK.
rem Drag the disc image (.iso) onto this file, or run: build_code_windows.bat D:\games\rayman3.iso
rem It runs build_code.py (next to this file) with Python 3.11 or newer. The first
rem run downloads an ARM compiler once (a few hundred MB); a build takes 5-15 minutes.
rem Copy r3v_code.bin, written next to the disc image, to ux0:data/r3vita/ on
rem the Vita. The file is made from your game: keep it to yourself.
title Rayman 3 Vita - game code file builder
if not exist "%~dp0build_code.py" (
  echo build_code.py is missing: unzip the whole Rayman3Vita-code-builder.zip
  echo and use build_code_windows.bat from the unzipped folder.
  goto end
)
if "%~1"=="" (
  echo Drag your Rayman 3 GameCube disc image ^(.iso^) onto this file.
  goto end
)
if not exist "%~f1" (
  echo Can't find %1
  goto end
)
rem Python: the py launcher from python.org first, then python on the PATH
rem (the Microsoft Store's stand-in for python prints nothing, so check the output)
set "PY="
py -3 --version >nul 2>nul && set "PY=py -3"
if not defined PY (
  for /f "tokens=1" %%v in ('python --version 2^>nul') do if "%%v"=="Python" set "PY=python"
)
if not defined PY goto nopython
%PY% "%~dp0build_code.py" "%~f1" --no-pause
goto end
:nopython
echo Python is not installed on this PC. Once only:
echo   1. Download Python 3.11 or newer from https://www.python.org/downloads/
echo   2. Run the installer. On its first page, tick "Add python.exe to PATH",
echo      then click "Install Now".
echo   3. Drag the disc image onto this file again.
:end
echo.
pause
