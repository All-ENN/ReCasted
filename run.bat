@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

echo =======================================================
echo          ReCasted - Ratchet and Clank PS4 Loader
echo =======================================================
echo.

set "GAME_DIR=%~1"

if "%GAME_DIR%"=="" (
    if exist "CUSA01073" set "GAME_DIR=CUSA01073"
    if exist "..\CUSA01073" set "GAME_DIR=..\CUSA01073"
    if exist "game\CUSA01073" set "GAME_DIR=game\CUSA01073"
    if exist "..\game\CUSA01073" set "GAME_DIR=..\game\CUSA01073"
)

if "%GAME_DIR%"=="" (
    echo Please enter path to CUSA01073 game directory.
    echo (Or drag and drop the CUSA01073 folder onto this bat file)
    echo.
    set /p "GAME_DIR=Path to CUSA01073: "
)

set GAME_DIR=%GAME_DIR:"=%

if not exist "%GAME_DIR%" (
    echo [ERROR] Game folder not found: "%GAME_DIR%"
    pause
    exit /b 1
)

echo.
echo Launching game from: %GAME_DIR%
echo -------------------------------------------------------
echo.

rcps4-probe.exe boot-linked.bin --app0 "%GAME_DIR%" --content-profile content.bin --patches patches.bin --user user --timeout 0

echo.
echo -------------------------------------------------------
echo Process finished with exit code %errorlevel%.
pause
