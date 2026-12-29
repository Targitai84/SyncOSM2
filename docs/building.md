# Building SyncOSM

## Native application for SYNC 3

The build script targets QNX SDP 6.5 on Windows and ARMv7 QNX. Install a licensed, compatible QNX SDK and set `QNX_SDP` to its installation directory. The script defaults to `C:/QNX650` if the variable is unset. It expects the Windows host tools under `host/win32/x86` and the target under `target/qnx6`.

### Required system libraries

Obtain compatible ARM QNX link libraries from an environment you are authorized to use. They are deliberately excluded from Git.

| File | Location in this checkout |
| --- | --- |
| `libEGL.so` | `src/lib/libEGL.so` |
| `libGLESv2.so` | `src/lib/libGLESv2.so` |
| `libscreen.so` | `src/lib/libscreen.so` |

Create the directory if necessary. The original development setup used matching libraries from the SYNC 3 image's `apps/usr/lib` directory. Use libraries for the target architecture and firmware. Do not commit or redistribute them without permission. The SDK supplies EGL/GLES headers; the project includes its Screen declarations in `src/qnx_screen.h`.

From the repository root, run `src\build.bat` in Windows Command Prompt. The output is `app/syncosm`. The script tries softfp and falls back to soft if linking fails.

If linking fails, check the SDK path and license, the three library filenames and their architecture. The head unit also needs compatible runtime libraries.

## Mapmaker

On Windows, install 64-bit MinGW-w64 GCC and put `gcc.exe` on PATH. Run `map-tools\src\build_win.bat` from Command Prompt. The output is `map-tools/mapmaker.exe`.

On Linux, run `sh map-tools/src/build_linux.sh` with GCC and the C development environment installed. The output is `map-tools/mapmaker`. The script currently requests static linking.

From `map-tools/`, use `mapmaker.exe --help` on Windows or `./mapmaker --help` on Linux for options. Build a map with an OSM PBF extract and verify it with `--check`. See the user guide for examples.

## Verify the build

From the repository root, check that app/syncosm exists after the QNX build. Install it with the QML resources and launch script according to the [user guide](user-guide-en.md). The executable targets QNX ARMv7 and cannot run directly on the development PC.

For a Mapmaker smoke check, run --help, build a small PBF extract and run --check on the output directory. The builder also checks its output by default. Keep index.smi and all region files together when copying the directory to USB.

    cd map-tools
    ./mapmaker -o maps/example -lang ru ro example.osm.pbf
    ./mapmaker --check maps/example

Create maps/ first and replace example.osm.pbf with an existing extract. On Windows use mapmaker.exe. See [the map format](FORMAT.md) for the relationship between the index and region files.

## Style resources

After editing app/syncosm_style.xml, regenerate its embedded fallback and verify it from the repository root.

    python tools/embed_style.py
    python tools/embed_style.py --check

Rebuild the native application to include the new fallback. Check for a USB style override when a change does not appear on the device. See the [developer guide](developer.md) for resource ownership and runtime behavior.

[Русская версия](building-ru.md)

## Check logs

The final map check writes the first 20 detailed errors and the total error count to the build log. The same details appear on the console. For a standalone check, Mapmaker writes mapmaker-check.log in the current directory by default. Use -log <file> or MM_LOG to choose another path. A failed check exits with code 2.

    mapmaker.exe --check maps/example -log example-check.log

## Repairing older OV12 maps

For older maps reporting `point far outside the cell` in OV12, `tools/repair_cells.py` can repair the affected drawing geometry and run the full Mapmaker check. Stop Mapmaker first. The following repairs the existing directory and restores the original files if validation fails.

    python tools/repair_cells.py map-tools/maps/example --in-place --mapmaker map-tools/mapmaker.exe

After an interrupted repair, run the same script with `--recover` on the map directory. Keep `.repair-in-place` if recovery fails.
