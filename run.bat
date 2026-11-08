@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

echo =======================================================
echo          ReCasted - Ratchet and Clank PS4 Loader
echo =======================================================
echo.

:: Language: 1=English (US), 8=Russian, 2=French, 3=Spanish, 4=German, 5=Italian, 7=Portuguese, 16=Polish, 19=Turkish, etc.
if not defined RC_LANGUAGE set "RC_LANGUAGE=1"

:: Red Zone AOT Protection: 0=disabled (default, high FPS), 1=enabled (for Intel 11th+ Gen CPU stability)
if not defined RC_RED_ZONE set "RC_RED_ZONE=0"

set "GAME_DIR=%~1"

if "%GAME_DIR%"=="" (
    if exist "CUSA01073" set "GAME_DIR=CUSA01073"
    if exist "..\CUSA01073" set "GAME_DIR=..\CUSA01073"
    if exist "game\CUSA01073" set "GAME_DIR=game\CUSA01073"
    if exist "..\game\CUSA01073" set "GAME_DIR=..\game\CUSA01073"
    if exist "CUSA01047" set "GAME_DIR=CUSA01047"
    if exist "..\CUSA01047" set "GAME_DIR=..\CUSA01047"
    if exist "game\CUSA01047" set "GAME_DIR=game\CUSA01047"
    if exist "..\game\CUSA01047" set "GAME_DIR=..\game\CUSA01047"
)

if "%GAME_DIR%"=="" (
    echo Please enter path to CUSA01073 or CUSA01047 game directory.
    echo (Or drag and drop the CUSA01073/CUSA01047 folder onto this bat file)
    echo.
    set /p "GAME_DIR=Path to game directory: "
)

set GAME_DIR=%GAME_DIR:"=%

if not exist "%GAME_DIR%" (
    echo [ERROR] Game folder not found: "%GAME_DIR%"
    pause
    exit /b 1
)

if not exist "gamecore.so" (
    echo.
    echo =======================================================
    echo [FIRST RUN] gamecore.so not found.
    echo Generating native boot image from game files...
    echo =======================================================
    echo.
    if exist "rc_prepare.exe" (
        rc_prepare.exe "%GAME_DIR%" .
    ) else if exist "rc_prepare.py" (
        python rc_prepare.py "%GAME_DIR%" .
    ) else if exist "tools\rc_prepare.py" (
        python tools\rc_prepare.py "%GAME_DIR%" .
    ) else (
        echo [ERROR] rc_prepare.py not found. Please run preparation manually.
        pause
        exit /b 1
    )
    if not exist "gamecore.so" (
        echo [ERROR] Failed to generate gamecore.so.
        pause
        exit /b 1
    )
)

if not exist "patches.bin" (
    if exist "patches\patches_1080p_30fps.bin" (
        copy /y "patches\patches_1080p_30fps.bin" "patches.bin" >nul
    ) else if exist "rc_patch.py" (
        python rc_patch.py patches.bin >nul 2>nul
    ) else if exist "tools\rc_patch.py" (
        python tools\rc_patch.py patches.bin >nul 2>nul
    )
)

echo.
echo Launching game from: %GAME_DIR%
echo -------------------------------------------------------
echo.

set "PATCH_ARG=--patches patches.bin"
if "%RC_NO_PATCHES%"=="1" set "PATCH_ARG=--no-patches"

if not exist "user" mkdir "user"

rcps4-probe.exe gamecore.so --app0 "%GAME_DIR%" --content-profile content.bin %PATCH_ARG% --user user --timeout 0 %*

echo.
echo -------------------------------------------------------
echo Process finished with exit code %errorlevel%.
pause
