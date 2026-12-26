<img src="icon.png" alt="Ridgeline mountain" width="128">

# Ridgeline

Ridgeline is a server plugin for Calcite 26.4.1. It sends distant terrain to players who use Distant Horizons or Voxy. Both can be on the same server with players who use neither.

| Client | Works with | Protocol |
| --- | --- | --- |
| Distant Horizons | 3.4.1 and 3.5.0 | `distant_horizons:msg`, version 17 |
| Voxy | Voxy with LOD Server Support (LSS) 0.25.0 or later for 26.4, or Voxy Server Side (VSS) 0.25.0 | `lss:*`, version 20 |

Voxy has no server protocol of its own. [LSS](https://github.com/VoX/lod-server-support) is an MIT-licensed mod that asks the server for chunk columns and hands them to Voxy. VSS is the same mod under another name. Players install Voxy and one of the two. Voxy's releases stop at 26.3, so on 26.4.1 they need a development build for now.

## What players see

Ridgeline serves terrain beyond the server view distance. It requests missing chunks from Calcite and reads the resulting snapshots in the player's dimension. Terrain keeps caves, block properties, biomes, and sky and block light. A chunk read for one mod also serves players of the other.

When blocks change, Distant Horizons players receive a new copy of the section, and Voxy players are told which columns to ask for again. A returning player only receives what changed since their last visit.

**Generation is on by default.** Exploring new areas can grow the world on disk. Full terrain also reveals underground blocks, including ores. Packet filters cannot hide blocks in the snapshots Ridgeline reads. Set `anti_xray = 1` before players connect if you want to hide caves and buried blocks from both mods.

With that setting, Ridgeline extends the first non-air block in each column down to the world floor and omits beacon data. Exposed ores remain visible. Trees, water and Nether roofs can hide the terrain beneath them. Changing the setting cannot erase terrain already saved by clients.

## Build and install

Use Clang with the wasm32 target, wasm-ld and Make. The default SDK location is `../calcite/plugins/sdk`. To use another checkout, run

```sh
make SDK=/path/to/calcite/plugins/sdk
```

Copy `build/ridgeline.wasm` and `build/ridgeline.toml` into the server's `plugins/` directory. Add this grant to `plugins/capabilities.toml` and restart Calcite with its matching Wasmtime library installed.

```toml
[plugins.ridgeline]
grant = ["modded_clients", "world_write", "events", "files", "persistence", "action_audit", "whole_world"]
```

| Capability | Used for |
| --- | --- |
| `modded_clients` | Talking to the client mods |
| `world_write` | Asking Calcite to load or generate chunks. Ridgeline never edits blocks |
| `events` | Noticing edits by players, pistons, falling blocks and explosions at once |
| `files` | Terrain prepared on disk |
| `whole_world` | Reading chunks in any region. Calcite splits a world into regions when players are far apart, and without this each player can only get terrain close by |
| `persistence` | Remembering across restarts when chunks changed, and what clients agreed to if Calcite stops a call |
| `action_audit` | Reading Calcite's record of every block change, including commands, growth and fluids |

`persistence` and `action_audit` are optional. Without `action_audit` Ridgeline only notices the listed events, and clients check their terrain again when they return. Enable distant generation in the DH client. LSS and VSS need no settings.

## Settings

Calcite creates `plugins/ridgeline/config.toml` on first load. Restart after editing. Use decimal integers. If you upgrade from 0.2, set `slices_per_tick = 24` in your existing file to use the new default.

| Key | Default | Range | Purpose |
| --- | --- | --- | --- |
| `distant_horizons` | 1 | 0 or 1 | Serve Distant Horizons clients |
| `voxy` | 1 | 0 or 1 | Serve Voxy clients through LSS or VSS |
| `radius` | 64 | 4 to 512 | Maximum distance in chunks along either axis |
| `generation` | 1 | 0 or 1 | Set to 0 to serve only loaded or cached terrain |
| `generation_radius` | 0 | 0 to 1875000 | DH clients request new terrain only within this many chunks of the center. 0 means everywhere |
| `generation_center_x`, `generation_center_z` | 0 | ±1875000 | That center, in Overworld chunks. Divided by 8 in the Nether |
| `updates` | 1 | 0 or 1 | Tell clients about block changes |
| `update_seconds` | 10 | 1 to 300 | How long to collect growth, fluids and command edits before sending them. Players' own edits go out within a second or so |
| `requests_per_second` | 2 | 1 to 64 | DH sections per player and second, counted separately for new terrain and for sync checks. Also limits how many may wait |
| `slices_per_tick` | 24 | 1 to 96 | 16-block-high chunk slices sampled for DH per tick |
| `columns_per_tick` | 4 | 1 to 16 | Chunks read for Voxy per tick, shared by all Voxy players |
| `compression` | 1 | 0 or 1 | Compress live terrain, with LZ4 for DH and Zstandard for Voxy |
| `bandwidth` | 0 | 0 to 1000000 | KB/s per player and mod. 0 means no limit |
| `total_bandwidth` | 0 | 0 to 1000000 | KB/s for all players together. 0 means no limit |
| `cache_seconds` | 120 | 1 to 3600 | Reuse time for terrain in memory |
| `anti_xray` | 0 | 0 or 1 | Set to 1 to send only the top of each column and omit beacon data |
| `level_prefix` | empty | Up to 63 letters, digits, `-` and `_` | Set a different one on each server behind a proxy, so DH keeps their terrain apart |
| `server_key` | empty | Up to 63 letters, digits, `-` and `_` | Lets DH reuse its folder when the server's address changes |
| `far_players` | 0 | 0 or 1 | Show LSS clients the players beyond their render distance. It reveals positions, so it is off |
| `far_player_distance` | 2048 | 128 to 16384 | How far those players show, in blocks |
| `far_player_markers` | 0 | 0 or 1 | Also allow markers for them |
| `map_data` | 1 | 0 or 1 | Let LSS fill map mods with this terrain |
| `baked_overworld` | 0 | 0 or 1 | Serve Overworld terrain from prepared files when anti-xray is off |
| `flight_prefetch` | 0 | 0 or 1 | Ask the local helper to prepare Overworld sections around moving players |

A config from 0.3 keeps working. Keys it lacks use these defaults, except `compression`, which stays off until you add it.

## Protocol support

Distant Horizons, protocol 17:

| Message | Ridgeline |
| --- | --- |
| Session config | Takes the lower limit of both sides, also when either changes mid-session or the player changes dimension |
| Level init | Sends the server key, level key and server time |
| Section request, with or without a timestamp | Answers with the section, or with an empty reply when the client's copy is current. A request for a coarse section also sends the detail 6 sections in it that changed |
| Section response, partial update, split payload | Up to 128 KiB per piece, with beacon beams |
| Cancel | Stops queued work and further pieces |
| Error replies | Rate limited, out of range, requires splitting and rejected |
| Close | Ends the session. Another protocol version gets a reason |

LOD Server Support, protocol 20:

| Message | Ridgeline |
| --- | --- |
| `handshake_c2s`, `session_config` | Agrees on Zstandard, far players and the policy field. Stays silent for other versions, as LSS does |
| `batch_chunk_req` | Up to 1,024 columns. Each request replaces the last one |
| `voxel_column` | Blocks, biomes, light, the time of the copy and its source |
| `batch_response` | Up to date, or not generated |
| `dirty_columns` | Changed columns within range |
| `region_summary_req`, `region_summary`, `col_stamps` | Let a returning client skip regions without changes |
| `far_player_prefs`, `far_player_roster`, `far_player_updates` | Positions, pose, equipment and mounts, if `far_players = 1` |
| `client_info` | Read and not needed |

## Performance and limits

The DH client accepts 500 KB/s by default, which is about three sections per second. To load terrain faster, raise `playerBandwidthLimit` in the client's DH config as well as `slices_per_tick` and `requests_per_second` on the server. LSS clients start slowly and speed up over some seconds. For a local server, `slices_per_tick = 96`, `requests_per_second = 20` and `columns_per_tick = 16` work well.

Calcite stops a plugin call after 10 ms of processor time or 20 million instructions. Ridgeline estimates its work and stays under 15 million instructions per tick for both mods together. If Calcite still stops a call, Ridgeline restores its clients' sessions, asks them to repeat lost requests, and halves its limit for five minutes. If the log shows this often, lower the settings or give the plugin more time with `tick-budget-ms`. Watch `/profile plugins` for budget overruns and `/tps` for slow ticks.

Calcite lets plugins hold 16 terrain tickets for 100 ticks by default, which limits how fast new terrain can generate. Raise `plugin-terrain-tickets` and lower `plugin-terrain-ready-ticks` in `calcite.properties` to go faster. This affects every plugin that reads terrain.

- One DH section spans 16 chunks. Ridgeline samples one section at a time and queues up to 80. While requests wait, growth, fluids and commands get one update every two seconds, the oldest first. A client's sections are sent in order, and one with three on the way waits before more are sampled for it. A section that is being sampled times out after 600 ticks.
- The memory caches hold 128 DH sections and 1,024 Voxy columns, in 16 MiB each.
- Ridgeline remembers the last change of up to 32,768 chunks. The record is saved when the server stops cleanly. After a crash, clients check their terrain again.
- Up to 256 players can have a session. A client may send 128 messages per tick.
- A chunk snapshot must fit below 4 MiB and within 65,535 NBT tags. A DH section can contain 4,096 material and biome pairs and 512 runs per column, and must fit in 8 MiB.
- Missing light arrays use zero block light and carry skylight down from above. Without a saved skylight layer above the terrain, the initial value is zero in the Nether and End and 15 elsewhere. Ridgeline reads up to 128 active beacons per section. It combines stained glass and pane colors into one tint per beam.
- Dimension IDs can contain up to 150 bytes. DH level keys encode dots as uppercase `D` and slashes as uppercase `S`.

## Prepare and reuse local terrain

Calcite can generate the area around a player in parallel. For a 256-chunk radius, round the player's block coordinates to multiples of 64 and set the center with `/pregen center X Z`. Run `/pregen shape square`, `/pregen radius 4096` and `/pregen start`. Wait for completion. This covers 262,144 chunks, including the corners of the request area.

Build the cache from a saved copy of that Overworld. The helper needs zlib, libzstd and a native Clang toolchain. Set `REGION` to the copy's `dimensions/minecraft/overworld/region` directory and `SERVER` to the Calcite server directory. Use a fresh destination for each build. For a world kept by the Aragonite storage plugin, set `REGION` to the copy's `dimensions/minecraft/overworld/storage/aragonite`, build with `make build/bake ARAGONITE=<its source folder>` and look for `r.*.arag` below. The native helper compresses each of the eight DH arrays as an independent Zstandard frame. A 256-chunk test area took about 1.4 GiB. Actual size depends on the terrain. Files for Voxy hold the 16 chunk columns of a section and come on top.

```sh
set -eu
make build/bake
files="$SERVER/plugins/ridgeline/files"
mkdir -p "$files"
stage=$(mktemp -d "$files/prepare.XXXXXXXX")
mkdir "$stage/voxy" # Leave this out if nobody uses Voxy.
find "$REGION" -name 'r.*.mca' -print0 | xargs -0 -r -P 10 -n 1 build/bake "$stage"
if [ -d "$files/baked" ]; then mv "$files/baked" "$stage.previous"; fi
mv "$stage" "$files/baked"
```

For a local server, set `baked_overworld = 1` and `requests_per_second = 64`. Set `generationRequestRateLimit = 64` in the DH client config. Restart Calcite and the client. DH still requests new terrain out to `radius`. This mode limits sync checks on reconnect to 24 chunks and four requests per second at most so new terrain can load first.

Ridgeline reads up to four files per tick and sends them as they are. It saves live DH samples on a cache miss and removes affected files after block edits. Sections with active beacons or more than 1 MiB of data use live chunks. The disk cache persists across restarts and grows with exploration. Delete it with Calcite stopped to reclaim space. Clear or rebuild it after a world replacement or an offline edit, and after command edits if `action_audit` is not granted. The files identify a position, so a cache from another world can send the wrong terrain.

## Follow moving players

On a local Linux server with the default world path, build `build/bake` as above. Install Python 3 and `inotifywait` from inotify-tools. Start the helper alongside Calcite with `python3 flight.py "$SERVER"`. It reads saved Overworld region files, Anvil's or Aragonite's as the world's `storage/pin.txt` says, and writes the plugin cache. Only Calcite generates chunks and saves the world.

Set `flight_prefetch = 1`, `generation = 1`, `baked_overworld = 1` and `anti_xray = 0` in the plugin config and restart Calcite.

The helper also prepares Voxy columns once `baked/voxy` exists in the plugin's files directory.

For faster generation during flight, set `plugin-terrain-tickets=512` and `plugin-terrain-ready-ticks=4` in `calcite.properties`.

Ridgeline reports up to 32 Overworld players every four ticks while active. The helper prioritizes outstanding client requests, fills gaps within 32 chunks and favors the direction of travel farther out. Eight workers encode saved sections. The helper uses Zstandard level 12 during play and level 17 for offline region builds. The plugin checks the current radius again before requesting up to 64 chunks per tick. Ordinary requests still work if the helper stops or a chunk is still in memory.

All Overworld players can trigger generation, including players without DH. The cache and world grow as players explore. The helper stops requesting new terrain below 12 GiB free on the cache drive. This leaves ordinary player requests enabled. Stop the helper before rebuilding the cache or replacing the world.

## Verify

Run `make test` with Node.js. Use `make test-bake` with Python 3 and a Node.js release with Zstandard support to compare the native Anvil reader with the WASM encoder. The test drives the compiled WASM through a simulated Calcite host and writes packet fixtures to `build/`.

To check the messages with the client mods' own classes, use Java 25 after `make test-bake`. Set `LIBRARIES` to your launcher's Minecraft libraries directory, `DH_JAR` to a Distant Horizons jar, and `LSS_JARS` to the LSS or VSS jar together with the jars nested in it, separated by colons. `VerifyLss.java` also needs the Minecraft client jar in `MC_JAR`.

```sh
deps=$(find "$LIBRARIES" -name '*.jar' | paste -sd:)
java -ea --enable-native-access=ALL-UNNAMED -cp "$DH_JAR:$deps" Verify.java
java -ea --enable-native-access=ALL-UNNAMED -cp "$LSS_JARS:$MC_JAR:$deps" VerifyLss.java
```

`Verify.java` decodes every DH message the server sends and checks all 4,096 columns and the checksum, including a 4.6 MiB section with 384 runs per column. `VerifyLss.java` does the same for LSS and encodes each column again to compare it byte for byte. A live client is still needed to check rendering and network delivery.
