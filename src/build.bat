@echo off
setlocal
rem ---------------------------------------------------------------------------
rem QNX SDP 6.5 ARMv7 build of syncosm (vector map renderer, Screen + EGL + GLES2).
rem Plain C. Output: ..\app\syncosm
rem
rem src\lib must contain link copies of the head unit libraries (taken from the
rem unpacked image, apps\usr\lib): libEGL.so, libGLESv2.so, libscreen.so.
rem EGL/GLES2 headers come from the SDP; screen.h is not in SDP 6.5, so
rem qnx_screen.h declares what syncosm needs.
rem
rem Floating point: first tries -mfloat-abi=softfp (VFP instructions, same
rem calling convention as soft), which makes tile building several times
rem faster. If that does not link with this SDP, it falls back to soft.
rem
rem GPS: syncosm reads NAV/NTFY_NavLocData itself (gps.c). The NS libraries are
rem loaded at run time with dlopen, so they are not linked here; the PAS
rem symbols they expect from the executable are exported through
rem syncosm_exports.list (--dynamic-list), nothing else is.
rem ---------------------------------------------------------------------------
set "QNXROOT=%QNX_SDP%"
if "%QNXROOT%"=="" set "QNXROOT=C:/QNX650"
set "QNXROOT=%QNXROOT:\=/%"
set "QNX_HOST=%QNXROOT%/host/win32/x86"
set "QNX_TARGET=%QNXROOT%/target/qnx6"
if not exist "%QNX_HOST%/usr/bin/qcc.exe" ( echo QNX SDP not found at %QNXROOT%. Set QNX_SDP. & exit /b 1 )
if not defined QNX_CONFIGURATION if exist "C:/Program Files (x86)/QNX Software Systems/license/licenses" set "QNX_CONFIGURATION=C:/Program Files (x86)/QNX Software Systems"
if not defined QNX_CONFIGURATION if exist "%QNXROOT%/install/qnxsdp/6.5.0/null/license/licenses" set "QNX_CONFIGURATION=%QNXROOT%/install/qnxsdp/6.5.0/null"
set "PATH=%QNX_HOST%/usr/bin;%PATH%"
cd /d "%~dp0"

set "LIBDIR=lib"
for %%L in (libEGL.so libGLESv2.so libscreen.so) do (
    if not exist "%LIBDIR%\%%L" ( echo Missing %LIBDIR%\%%L - copy it from the unpacked image ^(apps\usr\lib^). & exit /b 1 )
)

set "SRCS=main.c app.c smap.c style.c style_default.c xmlmini.c gps.c cluster.c track.c navdb.c navnorm.c route.c tiles.c render.c text.c labels.c plat_qnx.c navlog.c httpsrv.c pcmplay.c"
set "COMMON=-Vgcc_ntoarmv7le -O2 -g -Wall -marm -march=armv7-a -Wc,-std=gnu99 -I."
set "LIBS=-L%LIBDIR% -Wl,-rpath-link,%LIBDIR% -Wl,--dynamic-list=syncosm_exports.list -lEGL -lGLESv2 -lscreen -lz -lm -lsocket"

if exist "syncosm.new" del /q "syncosm.new"

echo Building syncosm (softfp + VFP)...
"%QNX_HOST%/usr/bin/qcc.exe" %COMMON% -mfloat-abi=softfp -mfpu=vfpv3-d16 -o syncosm.new %SRCS% %LIBS%
if errorlevel 1 (
    echo softfp build failed - retrying with -mfloat-abi=soft
    if exist "syncosm.new" del /q "syncosm.new"
    "%QNX_HOST%/usr/bin/qcc.exe" %COMMON% -mfloat-abi=soft -o syncosm.new %SRCS% %LIBS%
    if errorlevel 1 exit /b 1
)
if not exist "syncosm.new" ( echo BUILD FAILED: no output. Check license diagnostics. & exit /b 1 )

move /y "syncosm.new" "..\app\syncosm" >nul
echo Built: %~dp0..\app\syncosm
endlocal
