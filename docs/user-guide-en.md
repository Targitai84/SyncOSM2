# SyncOSM 2.0 — User Guide

Program version: **2.0.0**
Document date: 2026-12-24.

---

## 1. About

SyncOSM is a free offline navigator for OpenStreetMap maps or other maps converted from PBF, for Ford SYNC 3 factory head units (QNX 6.5, ARMv7, OpenGL ES 2.0). It consists of two parts:

- **QML page** (`app/SyncOSM.qml` and adjacent files) — the interface: map area, search, route, settings, About. The page draws UI elements on top of the navigation window.
- **Native renderer `syncosm`** (`src/`) — draws the map itself in a separate GLES2 window, reads maps from the flash drive, searches addresses and POIs, computes routes, guides along the route, reads the car GPS, and plays voice prompts. It is controlled by the page over local HTTP (`127.0.0.1:8093`).

Version 2.0 uses its own compact map format: only the required cells are read into memory, not the entire map. The first prototypes based on Organic Maps and Navit had to keep the whole map in memory, which put a high load on the CPU and RAM.

The project also contains:

- **Mapmaker** (`map-tools/`) — a builder of SyncOSM 2.0 maps from `.osm.pbf` files (OpenStreetMap, Geofabrik format).

The navigator does not use the internet. All maps, voice files and settings come from a USB flash drive (on a PC, from the emulator folders).

---

### Features

- Vector map rendering: areas, roads, railways, rivers, coastlines, buildings, borders, POI icons, labels for cities/streets/rivers/house numbers.
- Map modes:
  - 2D north-up and 2D heading-up (the map rotates);
  - pseudo-3D (tilt, 45° by default);
  - follow the car or free panning;
  - zoom from 7.0 to 20.5 (at street level — house numbers and small objects).
- `day` and `night` themes; on SYNC 3 the page switches the theme automatically according to the HMI day/night mode.
- Smooth car marker: between GPS fixes (once per second) the position is predicted from speed and angular speed, then smoothly blended to the new fix.
- The map is divided into cells that are loaded on demand and evicted from memory (budget `cache_mb`).
- Search:
  - cities and settlements;
  - streets and houses (the house number is searched in the context of the selected city/street);
  - POIs by category: fuel, charging, parking, hospital, pharmacy, police, hotel, shop, food, car repair, car wash;
  - name normalization (case, diacritics, keyboard layout/letters), word-based search;
  - global search for streets and POIs across the whole map and all open maps, without requiring a city (in maps built with the new mapmaker).
- Favorites (up to 100 entries) and recents (up to 25 entries), with deletion.
- Routing:
  - from the current position (or map center, if there is no GPS yet) to a point/address/POI;
  - intermediate points ("Stop here"), up to 5 route points (`ROUTE_MAX_VIA`);
  - fastest route (by time) or shortest route (by meters);
  - toll avoidance (a strong penalty on the cost of toll edges, but toll roads are still used when there is no alternative);
  - rerouting when leaving the route (100 m by default, `off_route_m`);
  - selection of the best start/finish on the nearest roads (up to 250 m from the start, up to 2000 m from the finish; for long routes the path is first searched on main roads, then on all roads);
  - the route is saved to `route.txt` and, after a restart, resumes automatically when GPS appears;
  - a route across a border is possible only if the maps are built into one map or connected by border portals (see section 3).
- Maneuver prompts: distances, arrival time, remaining distance/time, next action, lanes (if present in the data), roundabout exit.
- Voice prompts through the car's navigation audio channel (over radio/BT) or through prompt files; on/off with the speaker button, the state is remembered.
- Speed camera warnings (a camera ahead on the route or along the direction of travel) and overspeed warnings (if the OSM road has `maxspeed` or a camera with a limit is ahead).
- Cameras are displayed on the map, along with a speed limit/camera icon.
- On SYNC 3 the page removes the map window when the reverse camera is engaged, hides the map when heartbeat is lost, does not cover the cameras, and supports window layers/z-order/pipeline.

---

### Load on the head unit

Measurements on SYNC 3, RAM in MB, CPU in %. "Old map" — all of Europe; "current map" — a new map build.

| Stage | Old map (all of Europe) | Current map |
|---|---|---|
| Immediately after SYNC 3 starts (before SyncOSM) | RAM 1250, CPU 25–30% | — |
| SyncOSM start | RAM 1420, CPU 90% | RAM 1285, CPU 80% |
| Address search | — | RAM 1295, CPU 65% |
| Searching and computing a route longer than 2000 km | RAM 1550, CPU 70–80% | RAM 1328, CPU 70% |
| Route guidance | RAM 1450, CPU 25–35% | RAM ~1300, CPU 25–30% |

---

## 2. Installation on Ford SYNC 3

**What you need beforehand.** The device must have **FMods Tools** (version 2.8 or higher) and the **CUSTOM_APPS_LOADER** mod installed. Without them `autoinstall.sh` will stop with a message. Maps are prepared in advance on a PC (section 3) and copied to the flash drive separately.

1. Copy the `SyncMyMod` folder and the `DONTINDX.MSA` file to the **root of the USB flash drive** (not into `maps`). `SyncMyMod` must contain `autoinstall.sh` and the `app/` folder. `DONTINDX.MSA` is an empty service marker:

   ```
   <flash drive>/
   ├── SyncMyMod/
   │   ├── autoinstall.sh
   │   └── app/
   └── DONTINDX.MSA
   ```

2. Insert the flash drive into SYNC 3 and wait for the installation to finish. `autoinstall.sh` copies `app/` to the application directory (`APP_DIR`), sets permissions on `syncosm` and `run.sh`, creates a writable state folder `/fs/rwdata/fmods/apps/syncosm` (`APP_RW_FOLDER`), and registers the app in the app list (`APIM_JSON_PATH`). When "Installation completed. Remove the USB stick to reboot" appears, remove the flash drive — the device will reboot.
3. Put maps and additional files (voice, override settings) on the **USB flash drive** in the `maps/` folder. The installer does not copy maps.
4. After the reboot, launch the SyncOSM app. The page starts the renderer via `run.sh` itself if it is not running yet.
5. You can check the version and maps in the app: "Settings" → "About".

Manual process control on the device (from a shell):

```sh
sh /fs/rwdata/fmods/apps/syncosm/run.sh          # start if not running
sh /fs/rwdata/fmods/apps/syncosm/run.sh restart  # stop and start
sh /fs/rwdata/fmods/apps/syncosm/run.sh stop     # stop (SIGTERM)
sh /fs/rwdata/fmods/apps/syncosm/run.sh fg       # run in the foreground (debugging)
```

`run.sh` stores the PID in `/fs/tmpfs/syncosm.pid`. When the page is closed, the renderer exits on `/api/quit`, and if there are no requests from the page for longer than `idle_quit_ms` (20 000 ms by default), it exits by itself.

---

## 3. Creating maps

### 3.1 SyncOSM 2.0 format (brief)

A map is a folder:

- `index.smi` — header, block directory, overview cells (scales 0–9 and 9–11), main road graph G1, cities (`SMB_TOWNS`), border portals (`SMB_PORTALS`), map information (`sm_info_t`: name, additional languages, number of regions/cities, bbox, creation time, graph depths), and a list of regions.
- `rNNNN.smr` — regional files: detailed-scale cells, graph G0 (all roads), streets/houses by city, POIs, cameras.
- `version.txt` — where and when the map was built.

`index.smi` may also contain an optional global name index (`SMB_SIDX`/`SMB_SENT`); the new mapmaker creates it automatically. A map without this index is still readable, but global name search will not work on it — the map must be rebuilt.

Each file has a 64-byte header (`SM_MAGIC` "SOSM", structure version 1), raw-deflated (or uncompressed) blocks, and a directory of 32-byte entries (`kind`, `method`, `key`, `off`, `csize`, `usize`, `crc32`), sorted by `(kind, key)`. Blocks are read one at a time via `pread`, without `mmap`. The size of one regional file is limited to about 3.75 GB.

Coordinates use a spherical Mercator projection in meters (`mg`): `x = R·lon`, `y = R·ln(tan(π/4 + lat/2))`, `R = 6 371 000`. The world quadtree is `[-2^25, 2^25)`; a square at depth `d` has a side of `2^(26−d)`.

Cell detail bands: `SMB_OV8` (z 0–9), `SMB_OV10` (9–11), `SMB_OV12` (11–13), `SMB_DETAIL` (13–99), `SMB_HIGH` (buildings/house numbers/POIs, z from 15). The maximum region depth is 12.

### 3.2 Seas and water from `water_polygons.shp`

Mapmaker can take ready-made water polygons from the global OSMData shapefile `water_polygons.shp` (EPSG:3857), clip them to the bbox of the map being built (the bbox from the `.pbf` or `-bbox`, plus `-margin`), and write them into the map's cells as normal water. In this case no synthetic sea is built.

**Why it matters.** Previously the sea was built from fragments of the `natural=coastline` in the PBF, closed along the edge of the map. When several maps are placed next to each other, such a sea could flood neighboring countries and areas; to get the water right, an `earth` map of several gigabytes had to be kept alongside. Now water is stored only within the bbox of its own map, every map is self-contained, and `earth` is not needed on the device.

**Where to get the file.** `water_polygons.shp` weighs about 1.3 GB. It is needed only on the PC during the build; you do not need to copy it to the flash drive. Download the file and read its format description on the [OSMData: Water Polygons](https://osmdata.openstreetmap.de/data/water-polygons.html) page. Put it next to `mapmaker.exe` (as is, or extracted from `water-polygons-split-3857.zip`) or into the `water-polygons-split-3857/` subfolder. Mapmaker finds the file automatically:

- in the folder next to `mapmaker.exe`;
- in the current folder;
- in the `water-polygons-split-3857/` subfolder of those folders.

You can also specify the file explicitly: `-water path\to\water_polygons.shp`. `-nosea` disables both the synthetic sea and the automatic shapefile lookup; an explicit `-water` still loads the specified file. If no shapefile is found, mapmaker builds the synthetic sea from the coastline as before.

Water from the PBF itself (`natural=water`, rivers, lakes) remains in the map. When water is taken from a shapefile, a `water=<file name>` line appears in `version.txt`.

### 3.3 Quick map creation (Windows, `make_map.bat`)

Requirements: Windows 7 or newer, 64-bit; the ready `mapmaker.exe` and `regions.txt` must be present. The internet is needed only to download the `.osm.pbf` from Geofabrik; you can place a `.osm.pbf` next to `make_map.bat` in advance.

```bat
rem All *.osm.pbf in this folder -> one map (or Moldova if there are no files)
make_map.bat

rem Download (or use a ready-made) pbf by name from regions.txt:
make_map.bat moldova
make_map.bat moldova romania

rem Several countries in ONE map (border routing works inside it):
make_map.bat moldova romania

rem Also save names in Russian and Romanian:
make_map.bat moldova -lang ru ro

rem Clip to a rectangle (lat0,lon0,lat1,lon1) and set a buffer:
make_map.bat moldova -bbox 45.46,26.61,48.49,30.19 -margin 30
```

What `make_map.bat` does:

- With no arguments, it takes all `*.osm.pbf` next to it and makes one map out of them; if there are no files, it downloads/takes `moldova`.
- It looks up country names in `regions.txt` via `mapmaker.exe --find <name>` (554 Geofabrik regions). If `<name>-latest.osm.pbf` already exists, it uses it; otherwise it downloads it via `curl.exe` or PowerShell.
- The map name is made from the names of the input `.pbf` files without `-latest.osm.pbf`/`.osm.pbf`, joined with `-` (for example, `moldova-romania`). Output — `maps\<name>` in the mapmaker folder (for example, `map-tools\maps\<name>`).
- If `water_polygons.shp` is next to `mapmaker.exe` (or in `water-polygons-split-3857\`), the sea is taken from it automatically. `make_map.bat` has no separate water parameters.
- `make_map.bat` passes only `-lang`, `-bbox`, and `-margin` to mapmaker. The other capabilities (`-name`, `-region-mb`, `-tmp/-notmp`, `-log`, `--no-check`, `-v`, `-water`, `-nosea`) are available when calling `mapmaker.exe` directly (see 3.4).
- Result — copy the whole `maps\<name>\` folder to the flash drive under `maps\`.

### 3.4 Calling `mapmaker.exe` directly

```
mapmaker -o <map folder> [-lang xx yy ...] [-name <name>] [-bbox lat0,lon0,lat1,lon1]
         [-margin km] [-region-mb MB] [-tmp|-notmp] [-log <file>] [-v] [--no-check]
         [-water <file.shp>] [-nosea]
         a.osm.pbf [b.osm.pbf ...]
mapmaker --check <map folder>
mapmaker --find <country|region>
```

| Option | Default | Description |
|---|---|---|
| `-o <folder>` | required | Output folder (`index.smi`, `rNNNN.smr`, `version.txt`). |
| `-name <name>` | output folder name | Map name in `sm_info_t` and `version.txt` (up to 47 characters). |
| `-lang xx yy ...` | none | Also store OSM `name:xx`, `name:yy`, etc. in the map. **Up to 4 languages** (`SM_MAX_LANGS`). Language code — up to 3 characters, usually two letters (`ru`, `ro`, `en`, `uk`, `hu`...). In the map, names are stored separated by `0x1F`; an empty part = same as the main name. When displaying, the interface language is taken first (if stored in the map), then the main (native) name, then English, then any non-empty variant. |
| `-bbox lat0,lon0,lat1,lon1` | bbox from `.pbf` headers | Limit the map to a rectangle. |
| `-margin <km>` | `20` | Buffer around the bbox in km; needed so that maps join at their borders (portals). Works when a bbox is available (from `-bbox` or the `.pbf` header). |
| `-water <file.shp>` | auto | Use water polygons from the shapefile (EPSG:3857) instead of the synthetic sea. Water is clipped to the map bbox. The file is needed only on the PC during the build. |
| `-nosea` | off | Do not build the synthetic sea and do not pick up the shapefile automatically. An explicit `-water` still works. |
| `-region-mb <MB>` | `48` | Split regions if the raw data in a square exceeds this value (affects the number of `.smr` files). |
| `-tmp` / `-notmp` | auto: on for input > 1024 MB | Store large arrays in temporary files in the map folder (slower, but requires less RAM). |
| `-log <file>` | `mapmaker.log` (or `$MM_LOG`) | Diagnostic log with timestamps. |
| `-v` | off | Verbose output. |
| `--no-check` | off | Skip the automatic map check at the end. |
| `--check <folder>` | — | Check a finished map: read all blocks of all files, verify CRC, decompress, verify links of the graph/chains, G1/streets/POIs/cameras. Returns 0 on success. |
| `--find <name>` | — | Print the Geofabrik URL for the region from `regions.txt`. |

Mapmaker environment variables: `MM_THREADS` (number of region-writing threads, 1…20, default = number of CPUs), `MM_LOG` (default log path), `MM_TMP_MIN_KB` (size threshold for temporary files, for tests).

Examples:

```bat
mapmaker.exe -o maps\europe-east -lang ru ro -name "Europe East" -tmp ua.osm.pbf md.osm.pbf ro.osm.pbf
mapmaker.exe -o maps\moldova -water water_polygons.shp moldova-latest.osm.pbf
mapmaker.exe --check maps\europe-east
mapmaker.exe --find germany
```

### 3.5 What ends up in the map folder

- `index.smi` — overview map + main graph + cities + portals + region list (+ the optional name index for global search).
- `r0000.smr`, `r0001.smr`, ... — regional files (by square). Names are `rNNNN.smr` (up to 20 characters in `sm_region_t.file`).
- `version.txt`:

```
map=<map name>
created=YYYY-MM-DD HH:MM:SS
source=<input pbf files, comma-separated>
water=<water_polygons.shp>
origin=official | unofficial | mixed
name=<human-readable name, e.g. "Moldova Geofabrik">
```

The `water=` line is present if a shapefile was used during the build. `origin` is calculated from the names of the input files: if all end in `-latest.osm.pbf` — `official`; if none — `unofficial`; otherwise `mixed`. The `official` name is formed as `Geofabrik name`; for the others — `<file name> unofficial`.

Officiality rules:

- Official maps are sorted first.
- An unofficial map overlapping an official one (intersection more than 5% of the unofficial map's area) is marked with a warning in "About" and in the log; routing over it, when it overlaps an official map, is forbidden (the official map is considered priority).

### 3.6 Borders, portals and routes between maps

- An `SMB_PORTALS` block is written into `index.smi` — the main-road (G1) nodes that fall within the main bbox of the map (without the margin buffer). These nodes are the portals for joining maps.
- If the map has no bbox (neither in the `.pbf` nor `-bbox`), portals are not built — a route between this map and other maps will not work.
- At startup the navigator matches the portals of all open maps by coordinate and builds links (in the log: `nav: portal links between maps: N`). If there are no portals or the maps do not overlap, there are no links.
- Several countries in one map (`mapmaker a.osm.pbf b.osm.pbf`) produce a single road graph: a route across the border always works, portals are not needed.
- For a route into another map, the destination is searched within 2000 m of the point; the start — within 250 m. If there is no suitable road — the errors "no road nearby" / "no road at the destination".

### 3.7 Temporary files and build requirements

- With `-tmp` (or when the input is > 1 GB), temporary files `mm_nodes_*.tmp`, `mm_graph_ids_*.tmp`, `mm_geometry_*.tmp` are created in the map folder. After a successful build they are deleted. If the build is interrupted, they can be deleted manually.
- Without `-tmp`, large countries need a lot of RAM (~5 GB per 1 GB of `.pbf`). With `-tmp`, free disk space for the map folder is needed (usually several times the final size).
- At the end mapmaker runs the check (`--check`) itself; with `--no-check` it can be run separately.
- Build errors are written to `mapmaker.log` (or `-log`/`$MM_LOG`).

---

## 4. Voice prompts

The repository includes an English pack in [voice](../voice/). Copy the entire folder to the USB as maps/voice/. Keep voice.cfg and the MP3 files together.

Folder: `<flash drive>/maps/voice/`. It contains `voice.cfg` and sound files (mp3 or wav; if an extension is not found, the other of the `.mp3`/`.wav` pair is substituted).

`voice.cfg` format: `key = value`, comments start with `#`.

**Service keys:**

| Key | Default | Meaning |
|---|---|---|
| `volume` | `100` | Volume of the prompt files, 0…100 (the system volume is not changed). |
| `device` | `/dev/snd/pcmC2D1p` | QNX sound device. |
| `resource` | `0x33` | Audio arbiter resource (the navigation channel for apps). `0` — do not take the resource (inaudible while the radio is on). |
| `early_<speed>` | `early_0=400`, `early_60=1000`, `early_90=2000` | First (advance) prompt: `early_<km/h> = <meters before the maneuver>`. The line with the highest speed not exceeding the current speed is used. Up to 8 lines; if the file has at least one `early_`, the default values are replaced. |
| `speeding_on` | `1` | `1` — overspeed warning sound is on; `0` — off (toggled in the settings). |
| `speeding_tolerance` | `5` | Overspeed tolerance, km/h (0…50 in the settings). |
| `speeding_repeat` | `0` | Repeat the warning every N seconds while speeding; `0` — once. |

**Prompt keys (the value = file name relative to the voice folder):**

- Distance: `in_100m`, `in_200m`, `in_300m`, `in_500m`, `in_1km`, `in_2km`.
- Actions: `straight`, `slight_left`, `left`, `sharp_left`, `slight_right`, `right`, `sharp_right`, `uturn`, `keep_left`, `keep_right`, `roundabout`, `exit_1`…`exit_6`, `then`.
- Route points: `destination`, `arrive`, `waypoint`, `via`.
- Events: `route_start`, `recalc`, `camera`, `speeding`.

If a line is missing or a file is not found, that part of the prompt stays silent (up to 10 warnings `voice: ... no such file` are written to the log). Without `voice.cfg` there is no voice. A prompt is assembled from pieces: distance + action (+ "then" + second action). The first prompt is given in advance (using the `early_` table), the second about 6 seconds before the maneuver. Voice on/off — the speaker button on the map; the state is stored in `state_dir/voice.txt`.

A `voice.cfg` file is already present in `voice/`.

---

## 5. Limitations

- **Platform:** the target is Ford SYNC 3 (QNX 6.5, ARMv7, GLES2). The `app/syncosm` binary is built for QNX; it will not run on another CPU/OS.
- **Memory:** designed for a head unit with ~2 GB of RAM (shared GPU/CPU memory). Load measurements for the old "all of Europe" map and the current map are in section 1. If RAM is less than 2 GB, reduce `cache_mb`, `graph_mb`, and disable `map_cache`.
- **USB flash drive only:** on SYNC 3 maps are read from `/fs/usb0..3/maps`. The flash drive must be readable; for logs and QML settings saving, it must be writable. If the flash drive is read-only, interface settings will not be saved (an error message will be shown).
- **No internet:** no map downloads on the device, no online traffic, weather, or internet search. Maps are prepared in advance on a PC with mapmaker.
- **Map format:** only SyncOSM 2.0 maps are supported — folders with `index.smi` and `rNNNN.smr`.
- **Number of maps:** at most 16 maps are scanned at a time (`SMAP_MAX_MAPS` and `MAX_MAPS`).
- **Route:** up to 5 waypoints; the maximum number of visited nodes is 4,000,000 (`MAX_VISITED`); with a very long route and no connected main-road graph, a route may not be found. Routing over someone else's (unofficial) map that overlaps an official one is blocked.
- **Inter-map portals:** links between different maps work only through border nodes (portals). They are built if the map has a bbox (from the `.pbf` header or `-bbox`) and if there are main-road (G1) nodes in the bbox. If the maps were built without overlap/portals, a cross-border route will not be built.
- **Search:** the query is limited to ~255 bytes; no more than 20 results per query. Search runs over all open maps and across the whole map, not only the active map at the current point: a street or POI can be found without specifying a city. House numbers are still searched in the context of the selected city/street. Global name search works in maps built with the new mapmaker (containing the name index); old maps open but search locally only.
- **Voice:** only local files from `<flash drive>/maps/voice/` via `voice.cfg`; no speech synthesis. On SYNC 3 the sound goes through the navigation channel (`resource = 0x33`, device `/dev/snd/pcmC2D1p`); if the audio arbiter is busy/unavailable, prompts may not sound (the log shows `voice: audio arbiter...`). If the player is late, prompts older than 8 seconds are dropped.
- **Cameras and speeding:** overspeed warnings work only where the limit is known (`maxspeed` of the road or a camera with a limit); silence on roads without a limit is normal behavior.
- **HTTP API:** port 8093, bound to `0.0.0.0` (`INADDR_ANY`), without authentication. Intended for local control by the page; do not expose the port to an external network. A second `syncosm` instance exits if the port is busy.
- **Mapmaker:** limited to 64 input `.osm.pbf` files per run; map name up to 47 characters (`sm_info_t.name[48]`); regional file no larger than ~3.75 GB; without `-tmp` a lot of RAM is needed (~5 GB per 1 GB of `.pbf`); region building is split by default when >48 MB of raw data (`-region-mb`).

---

## 6. Troubleshooting

- **"Maps not found" / empty map:** check that the flash drive has a map folder with `index.smi` (and `.smr`) under `maps/`, that the maps are SyncOSM 2.0, and that the first flash drive with a `maps` folder is used (`usb0`…`usb3` order).
- **Old 1.x maps:** `*.bin` files are not supported; the log will contain `is a map of SyncOSM 1.x - make it again with map-tools 2.0`. Rebuild the map with mapmaker 2.0.
- **No logs:** by default `log = 0`. Enable "Debug log" in the settings or set `log = 1` in `syncosm.cfg` (`maps/syncosm.cfg` on the flash drive). Logs: `syncosm.log`, `syncosm-ui.log`, `syncosm.out` in `<flash drive>/maps` (or `/fs/tmpfs` if the flash drive is not writable).
- **The renderer does not respond / does not start:** kill the old process (`run.sh stop`); check that port 8093 is free (a second instance exits immediately). Look at `syncosm.out`/`syncosm.log`; for library loading errors you need `log = 1`.
- **Black map screen on a PC:** no maps in `maps/` (check `index.smi`), or the backend is not running / has crashed; see `runtime/logs/syncosm.log` and the backend console.
- **Settings/favorites are not saved on SYNC 3:** the flash drive must be writable; otherwise the page shows "Could not save to the maps folder". State (`state_dir`) is written to the internal partition `/fs/rwdata/...` and does not depend on the flash drive.
- **No voice:** check for `<flash drive>/maps/voice/voice.cfg` and the files; the log contains `voice: ...voice.cfg: N prompt(s)` and a list of missing files.
- **No cross-border route:** the maps must either be built into one map (several `.pbf` files in one mapmaker call) or have portals (bbox + main roads in the bbox) and overlap by coordinates. In the log: `portals: ...` and `nav: portal links between maps: N`.
- **"No road nearby" / "no road at the destination":** the point is more than 250 m (start) / 2000 m (finish) from a road, or the map has no graph (built without the required data), or the route goes to another map without portals.
- **An unofficial map overlaps an official one:** a warning in "About" and in the log; routing over the unofficial map is blocked, the official one is used. Remove one of the maps or build your own map with a different coverage.
- **The sea floods neighboring countries or the water is shown incorrectly:** the map was built without `water_polygons.shp` (synthetic sea from the coastline). Put `water_polygons.shp` next to `mapmaker.exe` and rebuild the map; a `water=...` line should appear in `version.txt`. The shapefile itself does not need to be copied to the flash drive.
- **A street or POI in another city/map is not found:** the map was built with an old mapmaker without the global name index. Rebuild it with the new mapmaker; old maps still work, but search locally only.

---

## 7. What is on the USB flash drive

The roots that the navigator reads on SYNC 3: `/fs/usb0`, `/fs/usb1`, `/fs/usb2`, `/fs/usb3`.

```
<flash drive>/
└── maps/
    ├── <map name>/               # one or more SyncOSM 2.0 maps
    │   ├── index.smi             # required map file: info, overview cells, G1, cities, portals
    │   ├── r0000.smr             # regional files (rNNNN.smr), as many as needed
    │   ├── r0001.smr
    │   ├── ...
    │   └── version.txt           # where and when the map was built (origin, name, created, source, water)
    │
    ├── syncosm.cfg               # OPTIONAL: settings override (overrides app/syncosm.cfg)
    ├── syncosm_style.xml         # OPTIONAL: custom map style (overrides built-in/app)
    ├── syncosm_font.bin          # OPTIONAL: custom label font (otherwise from the app folder)
    ├── lang/
    │   ├── en.txt                # OPTIONAL: override/add interface translations
    │   ├── ru.txt
    │   └── ro.txt
    ├── voice/
    │   ├── voice.cfg             # list of voice prompts and parameters (see section 4)
    │   ├── in_100m.mp3, left.mp3, right.mp3, ...  # prompt files (mp3 or wav)
    │   └── ...
    ├── syncosm.log               # written only when log = 1 (plus syncosm.log.1 when rotating > 4 MB)
    ├── syncosm-ui.log            # written by the QML page only when log = 1 (up to 600 lines)
    └── syncosm.out               # renderer stdout/stderr from run.sh only when log = 1
```

Important rules:

- The program takes maps from the **first** `maps` folder in the order `usb0` → `usb3` that contains at least one map; `maps` folders on the other drives are not scanned in this case. If there are several flash drives, keep the maps on the first one.
- Each map is a **whole folder** (copy the folder together with all `.smr` files and `version.txt`), not a separate file.
- Maximum 16 maps. Maps are sorted: official (`origin=official`) first, then unknown origin, then unofficial (`origin=unofficial`).
- Logs, `syncosm.cfg`, style, font, language and voice are searched in `maps` on the flash drives (`usb0`…`usb3`). If the flash drive is not writable, logs go to `/fs/tmpfs`.
- File priority: settings — built-in values → `<app folder>/syncosm.cfg` → the first found `<flash drive>/maps/syncosm.cfg`. Style — variable `SYNCOSM_STYLE` → `usb0..3/maps/syncosm_style.xml` → `<app folder>/syncosm_style.xml` → built-in style. Font — `SYNCOSM_FONT` → `usb0..3/maps/syncosm_font.bin` → `<app folder>/syncosm_font.bin`; without a font labels are disabled.
- Interface translations: `lang/<code>.txt` in the app folder, then `<flash drive>/maps/lang/<code>.txt` (overrides). English is the base; the selected language is added on top; missing keys are shown as-is (usually fallback English).
- Voice: `voice/voice.cfg` and the files are in `<flash drive>/maps/voice/`.

---

## 8. `syncosm.cfg` settings

Format: `key = value` lines; empty lines and lines starting with `#` or `;` are ignored; a comment after the value starts with `#` after a space. An unknown key is written to the log (`cfg: unknown key`), but does not prevent operation. The file is read by both the renderer (C) and the page (QML).

Default values (from `cfg_defaults()` in `src/app.c`):

| Key | Default | What it does |
|---|---|---|
| `port` | `8093` | HTTP server port of the renderer. The QML page connects to `127.0.0.1:8093`; if the port is changed, `api` in QML must be changed too. |
| `language` | `en` | Interface language: `en`, `ru`, `ro`. Letters, `_`, and `-` are allowed (file name `lang/<code>.txt`). |
| `log` | `0` | `1` — write logs (`syncosm.log`, `syncosm-ui.log`, `syncosm.out`) to `<flash drive>/maps`; `0` — do not write. Also enabled by a button in the settings. |
| `state_dir` | `/fs/rwdata/fmods/apps/syncosm` | State folder (last view, route, favorites, recents, modes). Trailing `/` is stripped. |
| `lat`, `lon` | `0` | Starting latitude/longitude if there is no `last_view.txt`. |
| `zoom` | `0` | Starting zoom (0 — show the whole map). Limited to 7.0…20.5. |
| `orient` | `0` (north) | `0`/`north` — north up; `1`/`course` — heading up. |
| `view3d` | `0` | `1` — start in pseudo-3D; `0` — flat map. |
| `tilt` | `45` | Pseudo-3D tilt angle, degrees. |
| `follow` | `1` | `1` — the map follows the car at startup. |
| `off_route_m` | `100` | Reroute if the car moves farther than this distance (in meters) from the route, 2 fixes in a row. |
| `snap_m` | `15` | Draw the car on the route/road line only if the GPS point is closer than this (meters). |
| `anim_fps` | `25` | Animation frame rate of the marker while moving (lower — less CPU load). |
| `gps_blend_ms` | `400` | Speed of blending the marker to the new GPS fix (ms). |
| `label_refresh_ms` | `1000` | How often (maximum) to recalculate labels while moving. |
| `map_cache` | `1` | `1` — render the map into a texture slightly larger than the screen and then move/rotate it every frame (less CPU); `0` — draw the map every frame. |
| `cache_mb` | `48` | Memory budget for the map cell cache (GPU+CPU+labels), MB. Logically unrestricted, but too small a value causes frequent cell reloading. |
| `graph_mb` | `48` | Cache budget for the road graph for routing, MB. The code uses `max(graph_mb, 4)`. |
| `msaa` | `4` | Number of anti-aliasing samples (4, 2, or 0; falls back if unsupported). |
| `touch` | `1` | `1` — the map window accepts touches; `0` — touches are passed to the page. |
| `swap_interval` | `1` | Buffer swap interval (vsync). |
| `zorder` | `10` | Z-order of the map window (must be below the HMI; the HMI page has z=100; the page usually sets 11). |
| `display` | `-1` | `-1` — default display; `0`, `1`… — display index (see `screen: display N` in the log). |
| `pipeline` | `-1` | `-1` — framebuffer; `2` — hardware layer 2 (like the stock map). Do not use 1 and 3. |
| `join_group` | `auto` | Service parameter of the window group (leave as `auto`). |
| `offset_x`, `offset_y` | `0` | Shift of the map window if the HMI scene is not at (0,0) of the display. |
| `theme` | `day` | Starting style theme (`day`/`night`); on SYNC 3 it then follows the HMI day/night mode. |
| `heartbeat_ms` | `3000` | Hide the window if the page is silent for longer than this (ms). |
| `idle_quit_ms` | `20000` | Exit (and release GPS/memory) if there are no requests from the page for longer than this; `0` — never. |
| `depth_bias` | `0` | `+1` — more detail at every zoom level (slower), `-1` — less. |
| `log_tiles` | `0` | `1` — a log line for each loaded cell (when `log = 1`). |
| `debug_show` | `0` | `1` — immediately show the map full-screen without the QML page. |
| `gps_file` | empty | TEST ONLY: read GPS from a JSON file instead of the car NAV. Format: `{"count":N,"lat":..,"lon":..,"heading":..,"speed_kmh":..,"fix":..,"err_m":..}`; when `count` changes, a new position is taken. |

Note: some fields (zorder/pipeline) are disabled in the settings interface, but the keys still work through `syncosm.cfg`.

Routing speeds are defined in the code (`g_route_speed[]` in `src/route.c`) and cannot be changed through `syncosm.cfg`: motorway 110, trunk 90, primary 70, secondary 60, tertiary 50, residential 30, unclassified 35, service 15, ramp 50, good dirt road 20 / bad 8, pedestrian 0, ferry 15, living zone 15 km/h. The final speed takes `maxspeed` into account (×0.9 if lower) and poor surface (×0.6), minimum 3 km/h.

---

## 9. Where the program writes data

### 9.1 State in `state_dir` (default `/fs/rwdata/fmods/apps/syncosm/`)

| File | Format | When it is written |
|---|---|---|
| `last_view.txt` | `lat = ...`, `lon = ...`, `zoom = ...` | On exit, when the window hides, and once every 60 s if the view has shifted or the zoom changed (only if the view shifted by more than 100 m or the zoom changed by ≥ 0.05; function `save_view_min`). Written via `.tmp` + rename, atomically. |
| `route.txt` | `dest = <lat> <lon> <name>` and `via = <lat> <lon> <name>` lines | When a route appears/changes or a waypoint is passed. Deleted when the route is canceled or completed (after "arrived" and a timer). On the next launch the route is restored when GPS appears. |
| `favorites.txt` | `lat;lon;title;address`, up to 100 lines | When a favorite is added/removed. A comment title is in the first line. |
| `recent.txt` | `lat;lon;title;address`, up to 25 lines (newest on top) | When a result is selected/a route to a point is built, and on deletion. Extra lines are trimmed (including automatically on load). |
| `route_mode.txt` | `shortest = 0/1`, `avoid_toll = 0/1` | When "fastest/shortest" and "toll/no toll" are toggled. |
| `voice.txt` | `on = 0/1` | When voice is turned on/off by the button. |

All these files are created in `state_dir`; the folder is created if necessary (`mkdir(..., 0777)`). On app reinstall, `autoinstall.sh` creates `APP_RW_FOLDER` again and preserves it across updates.

### 9.2 What is written to the flash drive (in `<flash drive>/maps`)

| File | Who writes it | Condition |
|---|---|---|
| `syncosm.cfg` | QML page when settings change (language, log, etc.) | Writes to the first existing `syncosm.cfg` in `maps` or creates it in the first writable `maps`. Keeps the other lines. |
| `voice/voice.cfg` | QML page when `speeding_on` / `speeding_tolerance` change | If a `voice.cfg` file is found (in `maps/voice` or in the app folder). |
| `syncosm_layer.txt` | QML page when the layer changes | Contains `pipe2` or `under`. |
| `syncosm.log` (+ `syncosm.log.1`) | Renderer (`navlog.c`) | Only when `log = 1`. Rotation: when the size exceeds 4 MB, the old file is renamed to `.1`. If `maps` is not writable on any flash drive, it tries `/fs/tmpfs/syncosm.log`. |
| `syncosm.out` | `run.sh` | Renderer stdout/stderr and `run.sh` messages, only when `log = 1`; into the first writable `maps` or `/fs/tmpfs`. |
| `syncosm-ui.log` | QML page | Only when `log = 1`; the last 600 lines (kept as a ring: old lines are dropped). |

`run.sh` also writes the PID to `/fs/tmpfs/syncosm.pid`. If `log = 0`, the renderer does not write `syncosm.log`/`syncosm.out`, and the page does not write `syncosm-ui.log`.

### 9.3 Settings changed by the interface

- Settings → language: saves `language = en|ru|ro` to `syncosm.cfg` (on the flash drive), immediately switches the texts and the label/search language.
- Settings → "Debug log": saves `log = 0|1` to `syncosm.cfg`, immediately enables/disables logging.
- Settings → "Overspeed warning" and "Tolerance": save `speeding_on` and `speeding_tolerance` (0…50) to `voice.cfg`.
- "No toll roads" and "Fastest/Shortest": go through C (`/api/route_toll`, `/api/route_mode`) and are saved to `state_dir/route_mode.txt`.

---

## 10. Interface language, style and font

- **Interface language:** `en`, `ru`, `ro` (a custom language can be added — see 10.1). Texts — `app/lang/<code>.txt`; you can override or add your own `<flash drive>/maps/lang/<code>.txt`. Keys `mv_*` — maneuvers, `err_*` — errors, `poi_*` — POI categories, `settings_*`, `about_*`, etc. Format: `key = text`, `%1` is substituted (for example, `mv_roundabout = Roundabout, exit %1`).
- **Language of map/search names:** chosen by the interface language. The order for choosing a name part: the part for the interface language → the main (native) name → the English part → the first non-empty one. Additional languages must be saved when building the map (`mapmaker -lang ...`).
- **Map style:** XML `syncosm_style.xml` (object groups by classes `k_sm_classes`, layers, colors, line widths by zoom, `day` and `night` themes, car colors, labels). Lookup order: `SYNCOSM_STYLE` (PC) → `/fs/usb0..3/maps/syncosm_style.xml` → `<app folder>/syncosm_style.xml` → the built-in copy in `style_default.c`. On SYNC 3 the theme switches with the HMI day/night mode; on a PC — via settings/API. If the style is missing/broken, the built-in one is used.
- **Label font:** file `syncosm_font.bin` (SDF atlas, generator `tools/make_font.py`; see the comment in `text.c`). Order: `SYNCOSM_FONT` → `/fs/usb0..3/maps/syncosm_font.bin` → `<app folder>/syncosm_font.bin`. If the font is not loaded, map labels are disabled (the other elements are drawn).

### 10.1 Adding your own interface language (Polish example)

Polish is convenient as an example: it has letters with diacritics (`ą ć ę ł ń ó ś ź ż`). Below is what is needed for the interface, map, search, and keyboard to work in `pl`.

1. **Translation file.** Copy `app/lang/en.txt` to `pl.txt` (UTF-8, without BOM). Translate the values after `=`; do not change the keys on the left. In the first line, set `lang_name = Polski`. The keys `kb_*`, `settings_*`, `about_*`, `poi_*`, etc. are ordinary strings; `%1` is replaced by a number. If a key is missing, the English text is used.
   - put it next to the program: `<app folder>/lang/pl.txt`
   - or on the flash drive without reinstalling: `<flash drive>/maps/lang/pl.txt` (this file overrides the installed one). The file on the flash drive works even if `pl.txt` is not in the app folder: it is overlaid on top of English.
2. **Select the language.** In `<flash drive>/maps/syncosm.cfg` (or `<app folder>/syncosm.cfg`) set `language = pl`. The code consists only of letters (underscores and hyphens are allowed), up to 15 characters. On startup the server applies it immediately: the interface takes `lang/pl.txt`, labels and search use the Polish part of names from the map.
3. **Polish map names.** Build a map with the language: `mapmaker.exe -o maps\poland -lang pl poland-latest.osm.pbf` (up to 4 languages separated by spaces; code up to 3 characters). The OSM tag `name:pl` is required — mapmaker stores it in the names separated by `0x1F`. When displaying, the interface language is taken first, then the main name, then English. **Important:** when choosing a name part, C compares only the first two characters of the language code (`smap_lang_part` in `src/smap.c`), so use the two-letter code `pl` for the map.
4. **Search without diacritics.** Normalization in C (`src/navnorm.c`) already folds Latin diacritics, including Polish ones: `ą→a, ć→c, ę→e, ł→l, ń→n, ó→o, ś→s, ź/ż→z`. The query "lodz" finds "Łódź", "gdansk" finds "Gdańsk". Nothing needs to be changed.
5. **Button in settings and switching from the interface.** The C side no longer restricts the language code to three values: `/api/language?code=...` accepts any code made of letters, `_`, and `-` (up to 15 characters). The page itself finds `lang/<code>.txt` in the app folder and in `<flash drive>/maps/lang/`; if the file is absent, all texts will be English (base `en.txt`), and map labels will be in the main (native) language. To add a choice in "Settings → Language", add a button in QML:
   - `app/SyncOSM.qml`, the line `model: [ { code: "en", label: "EN" }, ... ]` in the settings: add `{ code: "pl", label: "PL" }`. With 4 or more languages the buttons may not fit in a row — reduce `width: 58` on the language button if necessary.
   - Add the keyboard layout for the new language according to 10.2 (otherwise the English keyboard will remain when search opens).
6. **Font.** The current `syncosm_font.bin` (431 glyphs) already contains Polish letters (Latin Extended-A) and Cyrillic. If the new language has characters that are not in the atlas (for example, Greek, Turkish `ğ ş ı`, Arabic), the map labels will show `?` — you need a rebuilt atlas with those glyphs (`syncosm_font.bin` goes to the flash drive in `<flash drive>/maps/syncosm_font.bin` or to the app folder). QML interface text is drawn with the system font and does not need the atlas.
7. **Word-based POI category hints.** In `app/NavSearch.qml`, the `plain()` function removes only Romanian and Russian diacritics; if `poi_*_syn` in `pl.txt` contains words with Polish letters (for example, "drogeria", "żabka"), add replacements there `.replace(/[ąćęłńóśźż]/g, ...)` — otherwise the category hint for such a word will not work. Map search still works anyway (see point 4).
8. **Check.** Launch the app with `log = 1`: `syncosm.log` will contain `cfg: language = pl`, and after switching the language — `language: pl`. If the texts are still English, check the path `<flash drive>/maps/lang/pl.txt`, the UTF-8 encoding, and that there are no spaces before `=` in the keys.

### 10.2 Adding an on-screen keyboard layout (Polish example)

The keyboard is `app/NavKeyboard.qml`. It does not depend on the map language and emits: `typed(text)`, `backspace()`, `done()`. In its initial form it has 3 languages and 4 rows of keys (a digit row + 3 letter rows), plus a bottom row "language / space / done".

How it is arranged:
- `property int lang` — number of the current layout (0, 1, 2…).
- `langNames` — labels on the switch button (`RU`, `EN`, `RO`, …).
- `layouts` — an array of layouts; each layout is 4 rows of characters (the first is usually `1234567890`, the rest are letters). A key prints one character of the row `row.keys.charAt(index)`. There is only one case — lowercase (C search is case-insensitive).
- The language button increments the number cyclically: `kb.lang = (kb.lang + 1) % 3`.
- `keyH = (height - 4 * gap) / 5` — row height; 4 top rows + the bottom row = 5.
- Key width `keyW = Math.min((width - 11 * gap) / 12, 70)` — designed for a row of up to 12 keys. If a row has fewer characters, it is centered; more than 12 — the keys go off the screen.
- The space text in the bottom row is set by the ternary expression `kb.lang === 0 ? "пробел" : (kb.lang === 2 ? "spațiu" : "space")` — for a new language add your own branch (for example, `spacja`).
- `doneText` comes from `SyncOSM.qml` as the translation of the `kb_hide` key (in `pl.txt` translate it as "Gotowe").
- The starting layout when search opens is selected in `app/NavSearch.qml`, function `reset()`: `kb.lang = langCode === "ru" ? 0 : (langCode === "ro" ? 2 : 1)`. For Polish (index 3), add the branch `langCode === "pl" ? 3 : ...`. `langCode` comes from `cfg.language` in `SyncOSM.qml`.

Example: Polish layout (32 Polish letters do not fit into 3 rows of 10–12 keys, so we add a fifth row):

1. In `layouts`, add a fourth layout (index 3):
   ```js
   ["1234567890", "qwertyuiop", "asdfghjklł", "zxcvbnmąćę", "ńóśźż"]
   ```
   All letters are covered here: `ą ć ę ł ń ó ś ź ż` plus Latin letters; `q`, `v`, `x` are kept for the familiar layout.
2. In `langNames`, add `"PL"`: `["RU", "EN", "RO", "PL"]`.
3. Language button: `kb.lang = (kb.lang + 1) % kb.layouts.length` (instead of `% 3`) — then it will cycle through all layouts itself.
4. Fifth row: in `Repeater` replace `model: 4` with `model: 5`; in `keyH` replace `(height - 4 * gap) / 5` with `(height - 5 * gap) / 6`; in `property bool last: index === 3` replace with `index === 4` (the "backspace" key will be at the end of the last row).
5. Space: `text: kb.lang === 0 ? "пробел" : (kb.lang === 2 ? "spațiu" : (kb.lang === 3 ? "spacja" : "space"))`.
6. In `app/NavSearch.qml` (`reset()`): `kb.lang = langCode === "ru" ? 0 : (langCode === "ro" ? 2 : (langCode === "pl" ? 3 : 1));`.
7. Restart the application and select PL using the search language button.

Keyboard limitations: no Shift/uppercase, no long-press for alternative characters (only "backspace" repeats when held), no emoji, and no symbols like `@ # / :` — if needed, add a separate row or add the symbols to the existing rows (up to 12 per row). For a language with many letters (for example, Greek/Turkish), just add another row using the same pattern.

---

## 11. Using the interface

- **Map:** dragging pans the map (following the car is turned off); zoom buttons `+`/`−`; the left panel — "north/heading", "2D/3D", "return to car"; the right/bottom buttons — voice (speaker) and settings (gear); tapping the map drops a pin and shows the point card (`Go`/"Here only", "Stop here" for a waypoint, favorite, close).
- **Search:** an input line for an address/street/city/POI; POI categories (fuel, charging, parking, food, hotel, shop, pharmacy, hospital, car repair, car wash, police); "Favorites" and "Recents" tabs/buttons (tap — select, cross — delete). Long text in the field can be cleared with the cross. When a street/house is selected, the city remains in the line so that a house number can be entered immediately.
- **Route:** after selecting a point, "Go" builds the route; during the route the right panel shows arrival/time/distance, the next action, the "Fastest/Shortest" toggle, and a cancel button; the map shows the route line, the car marker, and the maneuvers.
- **Settings:** the "Settings" tab — language (EN/RU/RO), "No toll roads"/"Tolls allowed", "Fastest/Shortest", debug log (on/off), overspeed warning (if there are prompts/cameras), overspeed tolerance (0…50 km/h), scrolling. Close — the "Close" button or tapping the dimmer.
- **About:** version, the author line (comes from C via `/api/about`, field `credit`), description, list of maps (name, origin `[official]`/`[unofficial]`/`[mixed]`, build date), warnings about unofficial maps overlapping official ones.
- **Camera/reverse gear:** when the reverse camera is engaged or an RVC request is received, the page removes the map window and restores the HMI background; after leaving the camera, the map returns.
- **Window behavior:** the renderer window always lies below the HMI window (z=100); the page sends it the map rectangle and heartbeat; when the heartbeat is lost the window is hidden, and if there are no requests for more than 20 s the renderer exits.

---

## 12. Navigation and search: details

- **GPS:** the renderer subscribes to `NAV/NTFY_NavLocData` through the QNX broker (`NPSubscribe`), reading 96-byte `NAV_LOCdata` records (latitude, longitude, heading, accuracy, etc.). If there is no data for 20 s, it resubscribes; on exit it unsubscribes. Speed is calculated from neighboring points if NAV does not provide it.
- **Position prediction:** between fixes (1 Hz) the position is predicted from speed and turn rate (up to 1500 ms ahead + 250 ms lookahead), then the error is smoothly reduced over `gps_blend_ms`; on a jump > 60 m the smoothing is reset.
- **City search:** query normalization, splitting into words, binary search over sorted city-name tokens (`ttok`), search over the spatial grid of nearest cities (`tgrid`) for streets/houses; ranking by word match, city size, and distance. A house number is searched in the last part of the query if it is numeric and is not the only word.
- **POI search:** by map regions, starting with the nearest; filter by class and name words; sort by distance; the maximum number of results is what the caller passed (QML search — up to 20).
- **Global name index:** in maps built with the new mapmaker, search for streets and POIs by name goes beyond the current region and the active map. The index is stored in `index.smi` (`SMB_SIDX`/`SMB_SENT`), built during map creation from full names and words (queries shorter than 3 letters do not enter the index). Ranking is shared; local results remain first. House numbers are not served by this index — they are searched via the previous local path. Maps without the index still work, but search locally only.
- **Point address (`navdb_describe`):** the nearest city by grid, and if there are streets, the nearest house within 35 m/degree, otherwise the nearest named road within 80 m, then a named POI within 25 m; the address title and subtitle are formed.
- **Route:** start and finish snap to the nearest roads; for short routes (straight line < 36 km) — over all roads, for long ones — first over main roads (G1), and if that fails over all roads (G0). Forbidden/private roads (`SEF_DEST`) are used only within 3 km of the start/finish; isolated roads (`SEF_ISOLATED`) are not used as a start. One-way streets, U-turns, roundabouts, ramps, and toll roads are taken into account; with `avoid_toll` toll edges are 50 times more expensive. When building a route with waypoints, the "along the way" order is rearranged (heuristic based on the smallest increase in length). The search is limited to 4 million visited nodes. The route is built in a separate thread (`route_worker`), the graph cache is `graph_mb`.
- **Tracking:** if the car moves more than `off_route_m` (100 m) from the route line for 2 fixes in a row — rerouting (via `route_request` with the reroute flag). Arrival is determined by reaching the end of the route; after ~8 s the route is cleared.
- **Cameras:** the camera list comes from the map (`SMB_CAMS` by region), sorted by distance from the start of the route; a warning is issued for the next camera ahead within the specified lookahead; the camera's speed limit can be used for an overspeed warning if it is lower than the road limit.
- **Speed limit:** taken from the OSM road `maxspeed` (if set); an overspeed warning is sounded/shown when the limit + tolerance is exceeded. Where there is no `maxspeed` and no camera ahead — there is no warning.

---

## 13. Author

SyncOSM — **made by @Targ1ta1**.

---

## 14. Supporting the author

**SyncOSM** is completely free. The program reads SyncOSM 2.0 maps; any compatible `.osm.pbf` files are suitable for building maps (not only Geofabrik ones), which mapmaker converts into the SyncOSM format in advance.

If the program helped replace outdated or inaccurate Ford stock maps and you would like to thank the author, you can do so voluntarily:

- **USDT (TRC-20):** `TXf5PTZH7Vg97opXVYxdyYffZk2VSwLoCd`
- **USDT (ERC20):** `0x5d257dc4b41116fa52c04c984464c00501dc8b18`
