<p align="center">
  <img src="screens/Cover.png" width="420" alt="SyncOSM cover">
</p>

# SyncOSM 2

[Русская версия](README.ru.md)

Offline OpenStreetMap navigation for Ford SYNC 3. SyncOSM combines a QML interface with a native QNX map renderer and routing engine. Mapmaker converts OSM PBF extracts into vector maps that can be copied to a USB drive. Once installed, maps, search and routing work without an Internet connection.

## Features

- Vector maps with day and night styles, zoom, rotation and tilt
- GPS tracking, route calculation, turn guidance and optional voice prompts
- Address and POI search, map selection, favourites and recent destinations
- Mapmaker for preparing maps on Windows or Linux

## Screenshots

<table>
  <tr>
    <td><img src="screens/Screenshot_1.jpg" width="420" alt="SyncOSM screenshot 1"></td>
    <td><img src="screens/Screenshot_2.jpg" width="420" alt="SyncOSM screenshot 2"></td>
  </tr>
  <tr>
    <td><img src="screens/Screenshot_3.jpg" width="420" alt="SyncOSM screenshot 3"></td>
    <td><img src="screens/Screenshot_4.jpg" width="420" alt="SyncOSM screenshot 4"></td>
  </tr>
  <tr>
    <td><img src="screens/Screenshot_5.jpg" width="420" alt="SyncOSM screenshot 5"></td>
    <td><img src="screens/Screenshot_6.jpg" width="420" alt="SyncOSM screenshot 6"></td>
  </tr>
  <tr>
    <td><img src="screens/Screenshot_7.jpg" width="420" alt="SyncOSM screenshot 7"></td>
    <td></td>
  </tr>
</table>

## Getting started

1. Read the [user guide](docs/user-guide-en.md) for installation on SYNC 3, USB layout and settings.
2. Build Mapmaker for your computer using the [build instructions](docs/building.md). Obtain an OSM PBF extract and follow the map creation examples in the user guide.
3. Copy the entire generated map folder, including index.smi and all .smr files, into the maps directory on the USB drive. Keep the files together when updating a map.
4. Start SyncOSM on the head unit. Use the user guide for the supported installation procedure and controls.

The repository contains source code and resources. Prebuilt maps and QNX system libraries are excluded. Building the native application requires a compatible QNX SDK and authorized target libraries. The build guide lists their filenames and locations.

## English voice pack

The [voice folder](voice/) contains 32 locally synthesized English prompts and voice.cfg. Copy the folder to <USB>/maps/voice/ alongside your maps. The speaker button enables or mutes prompts. See the [user guide](docs/user-guide-en.md#4-voice-prompts) for settings.

## How it works

Mapmaker reads OSM geometry and tags on a computer, classifies features, builds drawing cells, road graphs and search indexes, and writes a map directory. On the head unit, the native process reads blocks as needed, draws the map through Screen and OpenGL ES, and processes GPS fixes and routes. QML controls the page and sends commands to the native process through its local HTTP client.

| Path | Contents |
| --- | --- |
| app/ | QML interface, launch script, configuration, styles, font and translations |
| src/ | Native QNX application, rendering, map access, search, routing, GPS and audio |
| map-tools/ | Mapmaker source, build scripts and region list |
| docs/ | User, developer, build and map format guides |
| screens/ | Cover and screenshots |

## Documentation

See the [changelog](CHANGELOG.md) for release changes.

| Topic | English | Русский |
| --- | --- | --- |
| Installation and use | [User guide](docs/user-guide-en.md) | [Руководство пользователя](docs/user-guide-ru.md) |
| Architecture and code | [Developer guide](docs/developer.md) | [Руководство разработчика](docs/developer-ru.md) |
| Binary map format | [Map format](docs/FORMAT.md) | [Формат карты](docs/FORMAT-ru.md) |
| Build and dependencies | [Building](docs/building.md) | [Сборка](docs/building-ru.md) |

## Code statistics

Physical lines, including comments and blank lines. Bundled minimp3, zlib and the generated style copy are excluded.

| Language | Files | Lines |
| --- | ---: | ---: |
| Batch | 4 | 249 |
| C | 31 | 22,643 |
| C headers | 35 | 1,896 |
| JavaScript | 1 | 159 |
| Python | 1 | 28 |
| QML | 7 | 2,590 |
| Shell | 3 | 165 |
| **Total** | **82** | **27,730** |

## Acknowledgements

Thank you to the **Fmods community** for sharing knowledge and supporting the project. Special thanks to **AuRoN** and **Pascal_Kolkman**, and to the testers who tried early builds on their head units and shared their feedback.

Many thanks to **EliAnt** for [sync3-carplay-cluster](https://github.com/eliant-code/sync3-carplay-cluster). The project’s research on Ford SYNC 3 instrument-cluster navigation helped make SyncOSM’s cluster guidance possible.

## Map data and license

Map data (c) OpenStreetMap contributors, available under the [Open Database License](https://www.openstreetmap.org/copyright). Provide appropriate attribution when distributing maps.

See [LICENSE](LICENSE) for the project's non-sale terms. Bundled third-party components retain their respective license notices.
