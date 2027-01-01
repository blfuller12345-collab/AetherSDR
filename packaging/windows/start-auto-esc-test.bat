@echo off
rem Runs this test copy of AetherSDR with its own copy of the settings, so the
rem installed version and its settings stay as they are.
title Auto ESC test
tasklist /FI "IMAGENAME eq AetherSDR.exe" 2>nul | find /I "AetherSDR.exe" >nul
if not errorlevel 1 (
  echo AetherSDR is still open. Close it first, then run this again.
  pause
  exit /b 1
)
if not exist "%~dp0AetherSDR.exe" (
  echo Unzip the whole folder first, then run this file from the unzipped folder.
  pause
  exit /b 1
)
set "AETHER_SETTINGS_DIR=%~dp0test-settings"
if not exist "%AETHER_SETTINGS_DIR%\AetherSDR.db" (
  mkdir "%AETHER_SETTINGS_DIR%" 2>nul
  copy /Y "%LOCALAPPDATA%\AetherSDR\AetherSDR.db*" "%AETHER_SETTINGS_DIR%\" >nul
  if errorlevel 1 echo Your settings could not be copied. AetherSDR will start with new ones.
)
start "" "%~dp0AetherSDR.exe"
