@echo off
rem Starts Looney Tunes: Acme Arsenal (recompiled). Extra options are passed on,
rem for example:  play.bat --fullscreen   or   play.bat --sandbox
rem Run AcmeArsenalRecomp.exe --help for the full list.
setlocal
cd /d "%~dp0"

if not exist "game\default.xex" (
    echo The game is not installed yet. This needs your own copy of
    echo Looney Tunes: Acme Arsenal for Xbox 360.
    echo.
    echo Drag your disc image ^(.iso^) or extracted disc folder onto install-game.bat,
    echo or run:  install-game.bat C:\path\to\acme-arsenal.iso
    echo.
    pause
    exit /b 1
)

AcmeArsenalRecomp.exe %*
set CODE=%ERRORLEVEL%
if not "%CODE%"=="0" (
    echo.
    echo The game exited with code %CODE%. The messages above say why.
    pause
)
exit /b %CODE%
