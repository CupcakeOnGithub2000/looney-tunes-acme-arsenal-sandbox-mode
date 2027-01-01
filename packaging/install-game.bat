@echo off
rem Installs your own copy of Looney Tunes: Acme Arsenal (Xbox 360) into game\.
rem   Drag your disc image (.iso) or extracted disc folder onto this file, or run:
rem   install-game.bat C:\path\to\acme-arsenal.iso [--force]
setlocal
if "%~1"=="" (
    echo Drag your Looney Tunes: Acme Arsenal disc image ^(.iso^) or extracted
    echo disc folder onto install-game.bat, or run:
    echo     install-game.bat C:\path\to\acme-arsenal.iso
    echo.
    pause
    exit /b 2
)
rem Resolve the path before changing directory, so relative paths work.
set "SOURCE=%~f1"
shift
cd /d "%~dp0"
acme_install.exe "%SOURCE%" --dest game %1 %2
set CODE=%ERRORLEVEL%
echo.
if "%CODE%"=="0" (echo Done. Start the game with play.bat.) else (echo Nothing was installed.)
pause
exit /b %CODE%
