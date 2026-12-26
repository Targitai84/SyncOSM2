@echo off
setlocal
rem Build the native Linux mapmaker from Windows through Ubuntu 24.04 in WSL.
where wsl.exe >nul 2>nul
if errorlevel 1 (
    echo ERROR: WSL is required. Install and initialize a WSL distribution first.
    goto failed
)
wsl.exe --distribution Ubuntu-24.04 --cd "%~dp0" --exec bash ./build_linux.sh
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" goto failed
exit /b 0

:failed
echo.
echo Linux build failed. Check the error above.
pause
exit /b 1
