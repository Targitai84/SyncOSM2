# SyncOSM 2 map format

A map is a directory, not a single file. Mapmaker writes an index and one or more region files. The native application opens the index at startup and reads individual blocks when needed. This keeps the full country graph and geometry off the heap on the head unit.

The authoritative structures, constants and block layouts are in [smformat.h](../src/smformat.h). The writer is [mm_write.c](../map-tools/src/mm_write.c), and the reader is [smap.c](../src/smap.c). Changes to the format must be coordinated between them and the modules that encode and decode each block.

## Directory layout

    maps/example/
      index.smi
      r0000.smr
      r0001.smr
      ...
      version.txt

The index stores metadata, the region list, overview cells, the main-road graph, towns and optional global search index. Region files contain detailed drawing cells, the full road graph, streets and houses, POIs and speed cameras. The actual region filenames and extents come from the index. The optional version.txt describes the build and source; it is not the binary index.

Region boundaries are chosen during map generation based on estimated data size. A region is a storage partition, while a drawing cell is a quadtree square at a particular detail level. A region can contain many cells. A map can also be linked to adjacent maps through portal nodes.

## Container layout

Each .smi or .smr file begins with sm_header_t, followed by block payloads and a sorted directory of sm_dirent_t records. The header is initially reserved and filled when the writer closes the file. The format uses little-endian fields and writes the shared C structures directly. Check structure sizes and alignment when porting to another architecture.

| Header field | Meaning |
| --- | --- |
| magic | SM_MAGIC, the SOSM signature |
| version | SM_VERSION, currently 1 |
| ftype | SMF_INDEX or SMF_REGION |
| nblocks | Number of directory entries |
| key | Region key, or zero for the index |
| bbox | Data extent in mg coordinates, x0/y0/x1/y1 |
| dir_off | Byte offset of the directory from the file start |
| created | Unix timestamp |

A directory entry identifies a block by kind and key. Entries are sorted by (kind, key), allowing binary search. The entry records the payload offset, stored size (csize), uncompressed size (usize), method and CRC32 of the uncompressed bytes. Method 0 stores bytes directly; method 8 uses raw DEFLATE without a zlib wrapper. The writer stores the original bytes when compression does not reduce size.

The reader locates the entry, reads its payload, inflates it when necessary and checks its CRC. smap_read and smap_read_region return allocated buffers owned by the caller. Their length output distinguishes a missing block from a read error when the returned pointer is NULL. See smap.h for the contract.

## Coordinates and cells

Geographic input is latitude and longitude in degrees. The format uses spherical Mercator with radius R = 6,371,000 m.

    x = R * longitude_in_radians
    y = R * ln(tan(pi/4 + latitude_in_radians/2))

The native conversion clamps latitude to ±85 degrees. X grows east and Y grows north. The quadtree world square starts at -2^25 on each axis and has side 2^26 mg units. At depth d, a square has side 2^(26-d). Its ix and iy are measured from the southwest corner. SM_KEY packs band, depth, iy and ix into a 64-bit key. Use the macros and helpers in smformat.h instead of duplicating the bit layout.

A projected unit is not a ground metre except at the equator. For local distances, nav_m_per_mg(y) returns 1 / cosh(y/R); multiply projected distances by this factor. Screen coordinates have Y increasing downward and are handled separately by the camera projection.

| Band | Depth | Zoom range | Stored in |
| --- | ---: | --- | --- |
| SMB_OV8 | 8 | 0–9 | index |
| SMB_OV10 | 10 | 9–11 | index |
| SMB_OV12 | 12 | 11–13 | regions |
| SMB_DETAIL | 14 | 13 and above | regions |
| SMB_HIGH | 14 | 15 and above | regions |

Ranges are defined in k_sm_bands. Higher bands can be drawn together. The high band adds close-up objects such as buildings and house numbers. Keeping overview cells in the index makes a broad view cheap to load.

## Drawing blocks

SMB_CELL contains a string table and a sequence of objects. Each object has a class and flags, an optional label index, and one or more rings or a line or point. A first point is encoded relative to the cell origin, followed by coordinate deltas. Variable-length integers and zigzag encoding make small signed deltas compact. SOF_RINGS indicates multiple rings; the even-odd rule handles holes. Other flags describe labels, bridges, tunnels, one-way arrows and ramps.

Mapmaker chooses classes from OSM tags and simplifies or clips geometry for the target band. The style XML maps classes to geometry groups and drawing layers. A road can be drawn in multiple passes, for example casing and fill, without duplicating the source geometry. The runtime decodes cells in tiles.c and uploads vertex data to the GPU on the render thread.

## Road graph

SMB_G0 contains detailed graph squares. Each square stores a header, neighbour square keys, nodes, adjacency entries, edges, restrictions, lane records, geometry and strings. Node references combine a neighbour slot and a node index. Adjacency entries identify an edge and the end from which it is traversed. Edge flags encode direction, tolls, access and other routing properties.

SMB_G1 contains main-road squares. A G1 edge can represent a chain of G0 edges; its geometry area stores references to that chain. Routing can use G0 near the endpoints and G1 farther away, then expand the chosen chain back into detailed geometry. G1 travel time is stored in tenths of a second in the edge name field. Consult sm_graph_hdr_t and sm_edge_t before changing these fields.

SMB_PORTALS lists border nodes in the index. Maps built with overlapping source data and compatible boundaries can link matching portal coordinates. The bbox and margin options influence which nodes are available. A missing buffer can prevent links even when two map directories are adjacent.

## Search data

SMB_TOWNS in the index contains town records and strings. SMB_STREETS is stored in a region under the town number and includes street and house records. SMB_POI and SMB_CAMS contain regional points of interest and speed cameras. Strings are referenced by offsets into their block's string pool.

Names can contain a primary name and additional language variants separated by byte 0x1F. Empty parts fall back to the main name. navnorm.c produces normalized search keys; display names remain available separately. Optional SMB_SENT pages contain search entities and strings. SMB_SIDX maps three-character token buckets to entity IDs. Short tokens and common words are omitted from the global index, while local search remains available for older maps.

## Building and validating

From the map-tools directory, after building Mapmaker, a typical command is

    ./mapmaker -o maps/example -lang ru ro example.osm.pbf
    ./mapmaker --check maps/example

On Windows use mapmaker.exe. See [building.md](building.md) and the [user guide](user-guide-en.md) for setup. Create the parent output directory first. Multiple PBF inputs can be combined into one map. Use -bbox with latitude/longitude bounds and -margin in kilometres when defining a core area with a surrounding buffer. The default margin is 20 km when a core bbox is available. A PBF header can provide the bbox. Without a core bbox the builder cannot create border portals.

Mapmaker reads and classifies OSM data, constructs the road network and search records, estimates and splits regions, builds cell indexes, writes region files, then writes the index. Water can come from a supplied shapefile, automatic water data or generated sea geometry; -nosea disables automatic sea processing. The final check runs by default unless --no-check is used. Validate the complete directory after copying it to USB.

## Changing the format

1. Identify the producer and consumer of the block. Start with smformat.h and search for its SMB_* kind.
2. Update both the Mapmaker encoder and the application decoder. Consider whether old maps can omit the new data or need a new format version.
3. Keep offsets, sizes, alignment, CRC and bounds checks consistent. Do not write pointers into on-disk structures.
4. Build a small map, run --check and exercise drawing, search and routing. Test old maps when compatibility is intended.

## Why the format is split this way

A head unit has limited memory and may read the map from a USB stick. Loading a complete OSM extract or a full country graph at startup would make startup and memory use depend on the entire map. The index is the entry point. A drawing cell, graph square or search block can be fetched independently. A region groups blocks into files, reducing the number of files while keeping the directory searchable.

The directory is searched on disk and small directory pages are cached by the reader. Blocks are read with pread and decompressed into caller-owned memory. The reader keeps a bounded number of region files open. Avoid mapping the entire USB file into memory. The tile and graph layers maintain their own caches with different lifetimes.

## Follow one road through the pipeline

1. A PBF way refers to node IDs. The PBF reader resolves those IDs to coordinates. Classification interprets tags such as highway, oneway, access and name.
2. Drawing preparation simplifies and clips geometry for the relevant bands. A road crossing a cell boundary can appear in multiple cells. Each cell carries the geometry and strings needed to draw it.
3. Graph preparation creates junctions, traversable edges and restrictions. It divides the network into graph squares and records connections across square boundaries. Main roads can be represented in G1 by chains of detailed edges.
4. The writer serializes and optionally compresses each block, recording its location and checksum. The index records where regional data belongs. A road is therefore available both as drawing geometry and as routing data, with different representations for each purpose.
5. During a drive, the tile loader requests visible drawing cells. A route request loads graph squares near the endpoints and, when selected by the routing logic, main-road squares for the middle section. Search records are read separately when the user searches for a destination.

## Extents, buffers and adjacent maps

The core rectangle identifies the intended coverage. A surrounding margin retains data near its boundary so independently built neighboring maps can contain matching road nodes. Portal matching depends on the input geometry and compatible coordinates. Two rectangles touching on a map do not by themselves guarantee a routable crossing. Combining extracts into one map is another option when a single regional dataset is preferable.

Use the same source snapshot where possible when building adjacent maps. If a border route fails, inspect the core bounds, margin, source coverage and portal blocks. Check a route inside each map first, then a route across the boundary. A successful container check confirms structural integrity; it cannot establish that every desired road is present or legally traversable.

## Validation after a format change

Run the checker on a freshly built small map and on the copied output. Check at least one broad view and one close-up view, a named street and POI, a local route and a long route. Include a boundary crossing when changing graph or portal code. Preserve the old map for compatibility testing when the format version remains unchanged.

## Block reference

The numeric kind values and field definitions come from smformat.h. A key has meaning only together with its kind and file. A zero key is common for a single block in a file.

| Kind | File and key | Contents |
| --- | --- | --- |
| SMB_INFO | Index, 0 | Map name, language slots, bounds, graph depths and region records |
| SMB_CELL | Index or region, cell key | Drawing objects for one band and square |
| SMB_G0 | Region, graph square key | Detailed nodes, edges, restrictions, lanes, geometry and strings |
| SMB_G1 | Index, graph square key | Main-road graph and references to chains of G0 edges |
| SMB_TOWNS | Index, 0 | Town positions, names, region references and street counts |
| SMB_STREETS | Region, town number | Streets and house numbers for one town |
| SMB_POI | Region, 0 | Points of interest and their classes |
| SMB_CAMS | Region, 0 | Speed camera positions, direction and speed limit |
| SMB_PORTALS | Index, 0 | Border node coordinates and references into G1 |
| SMB_SIDX | Index, token bucket | Optional normalized token to entity ID lists |
| SMB_SENT | Index, page number | Search entities, positions, names and town references |

### Drawing payload

The cell payload starts with a variable-length string count, then a length and bytes for each string. It continues with the object count. Each object starts with one byte of class and one byte of flags. A label flag adds a string index. A rings flag adds a ring count. Each ring has a point count followed by signed coordinate values encoded as zigzag varints. The first point is relative to the cell's low corner and subsequent points are deltas from the previous point. A point or line has one sequence. Area rings use the even-odd fill rule.

For example, a small road segment can be stored as a first offset and several short deltas. This reduces payload size and makes independent cell compression useful. Objects are stored in drawing order. The class controls which style group receives the geometry. Check the decoder in tiles.c before changing the sequence or optional fields.

### Graph payload

A graph block starts with sm_graph_hdr_t. It gives counts for neighbour keys, nodes, adjacency entries, edges, restrictions and lanes, and sizes for geometry and strings. The arrays follow in the order described in smformat.h. The first neighbour key identifies the current square. G1 also stores G0 square keys.

A node's adj0 points into the adjacency array. The next node's adj0, or the end of the array, bounds its entries. An adjacency value packs the edge index and the endpoint side. SM_REF combines a neighbour slot and a node index. SM_NONE denotes an absent reference. The edge's class and flags affect traversal, while its length and speed information contribute to cost. G0 geom points to encoded coordinates. G1 geom points to a chain of G0 edge references, and the name field carries travel time in tenths of a second. Interpret fields according to the graph level.

### Search payload

Town records identify the region containing the town's street block. A street record identifies a range in the house array. Names and normalized names refer to a string pool within the block. Search normalization is implemented in navnorm.c and must agree with the producer in mm_search.c.

The optional global index divides tokens by their first three normalized characters. Each bucket lists tokens and the IDs of matching entities. Entity pages hold the display names and positions. Local address search also works with maps lacking the optional index. Keep the display spelling and language variants available even when normalized search keys differ.
