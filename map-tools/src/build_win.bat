@echo off
setlocal
pushd "%~dp0"

where gcc.exe >nul 2>nul
if errorlevel 1 goto no_gcc

rem -static links libwinpthread and libgcc into the exe, so mapmaker.exe
rem runs on a PC without libwinpthread-1.dll / libgcc_s_seh-1.dll.
echo Building native 64-bit Windows mapmaker.exe with MinGW GCC...
gcc.exe -O2 -std=gnu99 -w -DMAPMAKER_MINGW -I. -Izlib ^
  mm_main.c mm_util.c mm_pbf.c mm_classify.c mm_geom.c mm_graph.c ^
  mm_search.c mm_sea.c mm_cells.c mm_write.c mm_check.c mm_deflate.c ^
  ..\..\src\navnorm.c ^
  zlib\adler32.c zlib\crc32.c zlib\inffast.c zlib\inflate.c ^
  zlib\inftrees.c zlib\zutil.c ^
  -static -lm -o ..\mapmaker.exe
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" goto build_failed

echo.
echo Built: map-tools\mapmaker.exe
popd
exit /b 0

:no_gcc
echo ERROR: gcc.exe was not found in PATH.
echo Install 64-bit MinGW-w64 GCC and add its bin folder to PATH.
goto failed

:build_failed
echo.
echo ERROR: Windows build failed with exit code %RC%.

:failed
popd
pause
exit /b 1
