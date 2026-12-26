@echo off
setlocal EnableDelayedExpansion
rem ---------------------------------------------------------------------------
rem  make_map.bat [country ...] [-lang xx yy]
rem
rem  Makes a SyncOSM 2.0 map (a folder: map, roads, address search, speed
rem  cameras, POIs) from OpenStreetMap data. Nothing to install: Windows 7 or
rem  newer, 64-bit.
rem
rem  make_map.bat                       all *.osm.pbf next to this file (one map),
rem                                     or Moldova if there are none
rem  make_map.bat romania               downloads it from Geofabrik (names: regions.txt)
rem  make_map.bat moldova romania       several countries -> ONE map, routes across
rem                                     the border work: maps\moldova-romania\
rem  make_map.bat moldova -lang ru ro   also keep the names in Russian and Romanian
rem  make_map.bat moldova -bbox 45.46,26.61,48.49,30.19
rem                                     keep only this bbox (default: the bbox from the
rem                                     .osm.pbf headers) plus a buffer
rem  make_map.bat moldova -margin 30    buffer around the bbox in km (default 20); the
rem                                     buffer is needed so maps meet at the border
rem                                     (border portals); needs -bbox or a bbox in the header
rem  Water: if water_polygons.shp is next to mapmaker.exe (or in
rem  water-polygons-split-3857\), each PBF map uses it for the sea and inland water.
rem  Only the water inside the map bbox is stored; the synthetic sea is skipped and
rem  each map is self-contained (no separate earth map on the device).
rem  mapmaker.exe -nosea             skip generated sea and automatic water shapefile
rem  mapmaker.exe -water file.shp    use an explicit shapefile for one build
rem  mapmaker.exe water-polygons-split-3857\water_polygons.shp -o maps\earth
rem  Result: maps\<name>\  ->  copy the whole folder to the USB stick, into maps\
rem ---------------------------------------------------------------------------
cd /d "%~dp0"
set "PBFS="
set "NAME="
set "LANGS="
set "INLANG="
set "OPTS="
set "NARGS=0"
for %%a in (%*) do set /a NARGS+=1

if "%~1"=="" goto local

:args
if "%~1"=="" goto check
if /i "%~1"=="-lang" (
    set "INLANG=1"
    shift
    goto args
)
if /i "%~1"=="-bbox" (
    set "OPTS=!OPTS! -bbox %~2"
    shift
    shift
    goto args
)
if /i "%~1"=="-margin" (
    set "OPTS=!OPTS! -margin %~2"
    shift
    shift
    goto args
)
if defined INLANG (
    set "LANGS=!LANGS! %~1"
    shift
    goto args
)
call :getone "%~1"
if errorlevel 1 goto fail
shift
goto args

:check
if defined PBFS goto convert

:local
for %%f in (*.osm.pbf) do call :addpbf "%%f"
if defined PBFS goto convert
call :getone moldova
if errorlevel 1 goto fail
goto convert

rem ---- download one region (or use the file already here) -------------------
:getone
set "URL="
for /f "usebackq delims=" %%u in (`mapmaker.exe --find "%~1"`) do set "URL=%%u"
if not defined URL (
    echo Unknown region "%~1". The names are in regions.txt.
    exit /b 1
)
for %%u in ("%URL%") do set "PBF=%%~nxu"
if exist "%PBF%" (
    echo Using %PBF% that is already here ^(delete it to download again^)
    call :addpbf "%PBF%"
    exit /b 0
)
echo Downloading %URL%
where curl.exe >nul 2>nul
if not errorlevel 1 (
    curl.exe -L --fail --progress-bar -o "%PBF%.part" "%URL%"
) else (
    powershell -NoProfile -Command "$ProgressPreference='SilentlyContinue'; Invoke-WebRequest -Uri '%URL%' -OutFile '%PBF%.part'"
)
if errorlevel 1 (
    echo Download failed.
    del /q "%PBF%.part" 2>nul
    exit /b 1
)
move /y "%PBF%.part" "%PBF%" >nul
call :addpbf "%PBF%"
exit /b 0

rem ---- add a .pbf to the list, its short name to the map name ----------------
:addpbf
set "F=%~1"
set "N=%~1"
set "N=!N:-latest.osm.pbf=!"
set "N=!N:.osm.pbf=!"
set "PBFS=!PBFS! "%F%""
if defined NAME (set "NAME=!NAME!-!N!") else (set "NAME=!N!")
exit /b 0

:convert
if not exist maps mkdir maps
set "LOPT="
if defined LANGS set "LOPT=-lang!LANGS!"
echo.
echo Converting%PBFS% -^> maps\%NAME%\
mapmaker.exe -o "maps\%NAME%" %LOPT% %OPTS% %PBFS%
if errorlevel 1 goto fail
echo.
echo Ready: maps\%NAME%\ - copy the whole folder to the USB stick, into maps\
if "%NARGS%"=="0" pause
exit /b 0

:fail
echo.
echo FAILED.
if "%NARGS%"=="0" pause
exit /b 1
