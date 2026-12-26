# SyncOSM 2 developer guide

[Русская версия](developer-ru.md) · [Map format](FORMAT.md) · [Build instructions](building.md)

## System overview

SyncOSM has three cooperating parts. The QML application owns the HMI page, controls and user interaction. A native QNX process named syncosm renders the map in a Screen window, receives vehicle position and calculates routes. Mapmaker runs on a development computer and converts OpenStreetMap PBF extracts into the files consumed by the native process. The device can operate offline once the map directory and optional resources have been installed.

The QML page communicates with the native process through a small HTTP API. Rendering and routing do not run in the QML engine. The map files contain drawing geometry, road graphs and search records prepared ahead of time, so the head unit does not need to parse OSM tags or build a road network while driving.

| Location | Responsibility |
| --- | --- |
| app/SyncOSM.qml | Page lifecycle, map viewport, navigation controls and API requests |
| app/NavSearch.qml, app/NavKeyboard.qml | Search and text entry UI |
| app/*Icon.qml | Turn, lane and POI symbols |
| app/FileIO.js, app/lang/ | Local UI helpers and translated strings |
| app/run.sh | Launch and stop integration, library paths and PID handling |
| src/ | Native application, map access, rendering, GPS, routing and audio |
| map-tools/src/ | Offline map conversion, compression and validation |
| tools/embed_style.py | Regenerates the embedded default style from the XML file |
| docs/ | User, developer, build and format documentation |

## Startup and shutdown

1. The QML page starts run.sh. The script prepares the library environment and manages the process PID in /fs/tmpfs/syncosm.pid.
2. main.c calls app_init, app_run and app_shutdown. app.c coordinates configuration, maps, the platform window and worker services. Signal handlers request a controlled exit through app_request_quit.
3. QML sends the viewport rectangle to /api/view. Repeated view requests keep the visible window alive. /api/alive keeps the process alive while the page is hidden, /api/hide hides the map, and /api/quit requests shutdown.
4. The main loop applies pending commands, consumes new GPS fixes, updates navigation and camera state, prepares visible tiles and draws when needed. The platform implementation connects the native window to the HMI.
5. Shutdown stops services and workers before releasing resources they might still access. When changing shutdown, check HTTP, GPS, route computation, tile loading, audio and graphics lifetimes together.

The heartbeat_ms and idle_quit_ms settings govern the relevant timeouts. For exact lifecycle behavior inspect the QML timer and the corresponding checks in app.c. The HTTP listener currently binds to INADDR_ANY. The QML client uses 127.0.0.1:8093. The API has no authentication and can change application state. Review exposure if the deployment environment changes.

## Configuration and resources

The native defaults live in cfg_defaults in app.c. cfg_set parses keys and cfg_load reads configuration files. The installed app/syncosm.cfg supplies the application configuration. A USB maps/syncosm.cfg can override settings. The loader checks the supported USB paths in order and uses the first matching override. Check cfg_load when adding a search location or changing precedence.

The map directory holds map folders, optional voice resources and configuration overrides. Font, style and language files are loaded from the configured locations with supported overrides. The default font atlas is app/syncosm_font.bin. The default style is app/syncosm_style.xml and its embedded copy is generated in src/style_default.c. Run python tools/embed_style.py --check after editing the XML and run the script without --check to regenerate the copy. An installed override can make a local style edit appear ineffective.

When adding a setting, define its default, parse it, apply it at the owning module and document its units and valid values in the sample configuration and user guides. Check whether it can change at runtime or requires a restart.

## State and ownership

Most coordination is in src/app.c. Search for every read and write before changing a shared variable.

| State | Purpose |
| --- | --- |
| g_cfg | Parsed configuration |
| g_cmd, g_cmx | Pending commands and the mutex protecting command transfer |
| g_cam | Camera position, scale, rotation and tilt |
| g_gps | GPS snapshot used by the main loop |
| g_car_x, g_car_y, g_car_h | Smoothed vehicle position and heading |
| g_follow, g_orient, g_tilt_on | Camera interaction and display modes |
| g_dirty, g_lab | Redraw and label state |
| g_dbs, g_ndb, g_dba, g_have_db | Open navigation databases, count, active database and readiness |
| g_route, g_rpos, g_route_ver, g_nmx | Current route, position on it, version and navigation mutex |
| g_job, g_rjmx, g_rjcv | Route worker job, mutex and condition variable |
| g_fav, g_rec, g_fmx | Favourites, recent destinations and their lock |
| g_vq, g_vmx, g_vcv | Voice queue and synchronization |

The main thread owns the graphics context and camera. HTTP requests are handled by a separate thread. Route computation, tile loading, GPS and voice have their own work paths. A mutex must cover the relevant reads as well as writes. A volatile flag alone does not make a compound operation thread safe. When transferring pointers, specify which thread owns the allocation and when it may be freed.

## Coordinates and time

Geographic coordinates are latitude and longitude in degrees. The map uses spherical Mercator coordinates called mg. bm_geo_to_mg and bm_mg_to_geo in smap.c perform the conversion. The projection has a latitude-dependent scale, so a difference in mg is generally not a distance in ground metres. Use nav_m_per_mg and the appropriate distance helpers in navnorm.c when calculating distances.

Camera scale is expressed in mg per pixel. cam_project and cam_unproject in render.c convert between map and screen positions. Screen Y increases downwards. Keep projection, rotation and tilt in mind when implementing hit testing or panning. Use navlog_now_ms for elapsed intervals. Check field definitions for units before mixing milliseconds, seconds, metres and km/h.

## Map loading and drawing

smap_init discovers map directories containing index.smi. The index describes regions and overview data. Region files are opened as needed, with a bounded open-file cache. smap_read and smap_read_region read and decompress individual blocks into allocated buffers. The caller frees successful results. A null pointer with length zero indicates a missing block, while length one indicates a read error. See smap.h for the contract.

Drawing data is divided into quadtree cells at several detail levels. tiles.c requests and decodes cells in a worker, then tiles_prepare transfers prepared data to graphics resources on the render thread. Do not issue OpenGL calls from the loader. The renderer selects visible cells based on camera position and scale. Style groups control appearance and visibility, while labels.c places text with collision checks. text.c loads the font atlas and draws glyphs. plat_qnx.c manages Screen, EGL, window visibility and input through the interface in plat.h.

For a new map feature, trace its OSM classification through Mapmaker, its on-disk representation in smformat.h, the tile decoder and the style or label consumer. A new class may need a style entry and a visibility rule as well as geometry. Test at the zoom levels where it is intended to appear.

## Search and navigation

navdb.c reads the navigation blocks, searches addresses and POIs, loads graph tiles and matches portals between compatible maps. Towns and optional global search indexes are in the map index; street and house records are stored in regions. Search returns records with positions that the UI can use for a pin or route destination. Graph tiles acquired through gtile_get remain pinned until gtile_unpin.

The regional G0 graph contains detailed roads. The index G1 graph provides a smaller main-road network for longer journeys. Portals connect compatible map coverage. route.c selects and searches the graph, constructs route geometry and derives maneuvers. Long routes can use G1 for the middle section and G0 near the endpoints, with a detailed-graph fallback where appropriate. See route_compute_via for the actual selection logic.

route_t holds the route points and cumulative distance and time arrays. route_locate finds a position along the route. The main loop updates navigation on GPS fixes in nav_on_fix and accepts completed work in nav_take_route. The worker computes outside the job lock. Route memory is released with route_free. Mode and toll preferences are passed into route computation; graph_mb controls the graph cache budget. When changing routing, inspect cancellation, replacement of an in-flight job, off-route detection and the JSON and voice consumers of maneuver data.

## GPS and voice

gps.c subscribes to the QNX NAV service in its own thread. gps_poll reports a new fix to the main loop. gps_snapshot copies state without consuming the new-fix indication and is suitable for other readers. The gps_file option supports a JSON position source for development. track.c smooths movement between fixes. Check gps_stop and the shutdown path when changing subscriptions.

Voice selection and queueing are coordinated in app.c. pcmplay.c handles audio playback and decoding. Voice resources are configured in voice/voice.cfg in the maps directory. Cancellation must account for both queued phrases and active playback. Inspect voice_player, voice_stop and pcm_play_abort together.

## HTTP and QML contract

httpsrv.c accepts requests using a select-based server loop. The application handler in app.c parses requests and returns JSON. The QML request helper in SyncOSM.qml provides the client side. Look at both the handler and the QML call site for parameter names and response shapes.

| Endpoint family | Purpose |
| --- | --- |
| /api/view, /api/hide, /api/alive, /api/quit | Window lifecycle and process heartbeat |
| /api/zoom, /api/pan, /api/center, /api/home | Camera control |
| /api/search, /api/tap, /api/pin | Search and map selection |
| /api/route_to, /api/route_via, /api/route_cancel | Route requests and cancellation |
| /api/route_mode, /api/route_toll | Routing preferences |
| /api/status, /api/about | Runtime and map information |

Some requests change protected state directly. Others enqueue commands for the main loop. Keep graphics operations on the main thread. When extending a response, check how the UI handles missing fields and update translations if new user-facing strings are introduced.

## Mapmaker pipeline

The binary map format is described in [FORMAT.md](FORMAT.md). The following sequence explains why preparation happens on the computer.

1. mm_main.c parses options and coordinates the build. mm_pbf.c reads OSM PBF data and resolves node coordinates for ways. Input may include several extracts for one map.
2. mm_classify.c interprets OSM tags. mm_geom.c simplifies and clips geometry. Classification decides which objects are drawable or routable and which names and attributes to retain.
3. mm_sea.c handles water geometry. A supplied shapefile or automatic water processing can provide polygons; -nosea disables automatic sea processing. The output contains the water data needed for the map itself.
4. mm_graph.c builds the road network and cross-region or cross-map connections. mm_search.c prepares towns, streets, addresses and POIs. Names and language variants are stored for later lookup.
5. The builder estimates data size and partitions the map into regions. mm_cells.c builds drawing cells at different detail levels. Regions are storage units; cells are spatial drawing units.
6. mm_write.c writes the block containers and mm_deflate.c handles compression. Region files are written before the final index. mm_check.c validates the result by default. --no-check skips that final check.
7. The output directory includes index.smi, region .smr files and version.txt. Copy the whole directory to the device. Run the checker on the copied directory when investigating transfer problems.

Use map-tools/mapmaker --help on Linux or mapmaker.exe --help on Windows for supported options. The Windows make_map.bat wrapper can use local PBF files or download named extracts. The -bbox and -margin options control the extent and surrounding buffer. The buffer helps adjacent maps share matching road portals. The -lang option retains additional name variants.

| Source | Main role |
| --- | --- |
| mm.h | Shared Mapmaker types and interfaces |
| mm_pbf.c | PBF decoding and node lookup |
| mm_classify.c | OSM tag interpretation |
| mm_geom.c, mm_cells.c | Geometry processing and drawing cells |
| mm_graph.c | Road graph and portals |
| mm_search.c | Search records and indexes |
| mm_sea.c | Water geometry |
| mm_write.c, mm_deflate.c | Containers and compression |
| mm_check.c | Output validation |
| mm_util.c | Allocation, temporary storage and diagnostics |

## Making changes

For a new object type, start with OSM tag classification and decide what information the application needs. If the binary layout changes, update smformat.h, the writer and every reader together. Decide whether old maps can omit the new block or require a version change. Build a small extract, validate it and inspect the feature at the intended zoom levels.

For a maneuver change, trace the request through route_request and route_compute_via, then nav_take_route, nav_on_fix, nav_json and voice selection. Exercise route cancellation and deviation as well as the normal path. For a UI string, add the key to the language files and use the QML translation helper. For a configuration option, update defaults, parsing, use and documentation.

## Debugging checklist

- No map window: inspect run.sh output, /api/status, the view heartbeat and Screen messages.
- No GPS fix: inspect GPS state and gps: log messages. Use gps_file to reproduce a position on a development setup.
- Empty search or failed route: check index.smi and all region files, database readiness, coverage and Mapmaker validation.
- Missing labels: check font loading, style visibility and text: messages.
- Unexpected style: check USB overrides and run embed_style.py --check.
- Shutdown problems: inspect the log sequence for quit, HTTP completion and GPS unsubscribe. Check worker ownership and outstanding work before freeing maps.

Enable log = 1 in the configuration for device diagnostics. The log is written under maps on USB when available, with a fallback under /fs/tmpfs. Running sh run.sh fg sends logs to stderr. See [building.md](building.md) for build prerequisites and [the user guide](user-guide-en.md) for installation and settings.

## Reading a frame from input to display

1. The QML viewport sends its position and size to /api/view. The HTTP handler records the requested window state. The main loop applies it through the platform layer.
2. GPS fixes update g_gps and the navigation state. track.c interpolates the displayed pose. Follow mode updates g_cam from the vehicle pose; panning and other camera commands can change the mode.
3. draw_frame prepares the view. Camera scale and visible bounds determine the drawing bands and cell keys. tiles_prepare requests missing cells and returns the available tiles.
4. loader_main reads a block through smap_read, and build_tile decodes geometry and labels into CPU data. The render thread uploads ready geometry. A missing cell can appear on a later frame when tiles_take_ready signals new work.
5. The renderer uses style layers to draw geometry. labels.c selects label placements and text.c draws glyphs from the font atlas. Screen and EGL integration is in plat_qnx.c.

For a blank map, follow this sequence in order. Check viewport visibility, camera coordinates and map coverage before investigating style or GPU data. For intermittent missing tiles, inspect loader state and the tile cache budget. The graph cache and tile cache have separate budgets.

## Units and data ownership

| Value | Meaning |
| --- | --- |
| lat, lon | Geographic degrees |
| x, y in map structures | Projected mg coordinates |
| camera_t.mpp | Projected units per screen pixel |
| route_t cumulative distances | Ground metres |
| route_t cumulative times | Seconds |
| Road speed fields | km/h, with zero used for unknown limits |
| navlog_now_ms | Elapsed-time clock in milliseconds |

The same coordinate can be represented in geographic degrees, projected map units or screen pixels. Convert at module boundaries. Use camera projection for screen hit testing and the latitude-dependent distance helpers for ground distances.

A pointer into a decompressed block is valid only until the caller frees that block. A graph tile obtained from the graph cache must remain pinned until its last use. A route result may be replaced or cancelled while a worker is active. Follow route_request, the worker and nav_take_route together when changing ownership.

## Change a feature end to end

To add a drawable OSM feature, first choose the classification and the zoom levels where it should appear. Update the shared class definitions and style names, Mapmaker classification and cell generation as needed. Then check decoding, style parsing, rendering and label behavior. Rebuild the style fallback when changing the default XML. Build and validate a small map, then inspect the feature at the boundaries between bands.

For a new search field, follow the producer in mm_search.c and the consumers in navdb.c. Decide whether the field belongs in a local street/POI block or in the optional global index. Keep display text and normalized search keys separate. Check searches with language variants and maps built before the new field existed.

For a new route preference, trace the QML control, HTTP handler, configuration and route request through route_compute_via. Check both G0 and G1 costs and any fallback. Verify route cancellation, recomputation and the reported maneuver information.
