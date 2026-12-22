<img src="icon.png" alt="Ridgeline mountain" width="128">

# Ridgeline

Ridgeline is a server plugin for Calcite 26.4.1. It sends low-detail terrain to Distant Horizons 3.4.1 clients over `distant_horizons:msg`, protocol 17. Players without the mod can join as usual.

## What players see

Ridgeline serves terrain beyond the server view distance. It requests missing chunks from Calcite and reads the resulting Anvil snapshots in the player's dimension. Each 64×64 section preserves all 4,096 columns, including caves, block properties, per-block biomes and available sky and block light. The plugin sends the result in pieces of up to 128 KiB. DH builds coarser levels on the client.

**Generation is on by default.** Exploring new areas can grow the world on disk. Full terrain also reveals underground blocks, including ores. Packet filters cannot hide blocks in the snapshots Ridgeline reads. Set `anti_xray = 1` before players connect if you want to hide caves and buried blocks.

With that setting, Ridgeline extends the first non-air block in each column down to the world floor and omits beacon data. Exposed ores remain visible. Trees, water and Nether roofs can hide the terrain beneath them. Changing the setting cannot erase terrain already saved by clients.

## Build and install

Use Clang with the wasm32 target, wasm-ld and Make. The default SDK location is `../calcite/plugins/sdk`. To use another checkout, run

```sh
make SDK=/path/to/calcite/plugins/sdk
```

Copy `build/ridgeline.wasm` and `build/ridgeline.toml` into the server's `plugins/` directory. Add this grant to `plugins/capabilities.toml` and restart Calcite with its matching Wasmtime library installed.

```toml
[plugins.ridgeline]
grant = ["modded_clients"]
```

Enable distant generation in the DH client. The client must announce the channel in play for Calcite to deliver queued responses.

## Settings

Calcite creates `plugins/ridgeline/config.toml` on first load. Restart after editing. Use decimal integers. Upgrading keeps your existing file. If you upgrade from 0.3 or earlier, set `slices_per_tick = 48` in it to use the new default.

| Key | Default | Range | Purpose |
| --- | --- | --- | --- |
| `radius` | 64 | 4 to 512 | Maximum distance in chunks along either axis to a section center |
| `requests_per_second` | 2 | 1 to 64 | Limits outstanding requests and average requests per second. Separate generation and sync budgets refill each tick |
| `cache_seconds` | 120 | 1 to 3600 | Reuse time for sections in memory. Disk files have no time limit |
| `generation` | 1 | 0 or 1 | Set to 0 to serve only loaded or cached terrain |
| `updates` | 1 | 0 or 1 | Send updates after observed block changes |
| `slices_per_tick` | 48 | 1 to 96 | Work per region per tick, counted in 16-block-high slices of average terrain. Complex slices count as more. The limit of 10 million WASM instructions per tick is reached at 40 |
| `anti_xray` | 0 | 0 or 1 | Set to 1 to send only the top of each column and omit beacon data |
| `baked_overworld` | 0 | 0 or 1 | Serve initial Overworld requests from prepared files when anti-xray is off |
| `flight_prefetch` | 0 | 0 or 1 | Ask the local helper to prepare Overworld sections around moving players |

The manifest requests `world_write` for terrain tickets, `events` for updates and `files` for the optional disk cache. Calcite grants these on request. Ridgeline never edits blocks.

## Performance and limits

A live Fabric client saved terrain beyond the server view distance in the Overworld, Nether and End with Calcite's default 10 ms deadline. Overworld sections took 2 to 5 seconds in that run. In a separate Wasmtime test that repeated the same loaded chunk 16 times, the first response moved from tick 136 to tick 42. Generation, queue depth and terrain complexity affect delivery time.

On a busy server, set these in `calcite.properties`. They apply to all plugins together.

```properties
plugin-terrain-tickets=256
plugin-terrain-ready-ticks=40
```

A section that must be generated needs 16 tickets. Calcite's defaults are 16 tickets, each held for up to 100 ticks, so at most one such section can be generated every five seconds. Chunks were ready 5 to 10 ticks after the request in tests with 25 players, so the shorter hold frees most tickets sooner.

Use a Calcite build with #1544, merged on 22 December 2026 after that day's nightly. Builds with a plugin API older than 1.8 also copy every mob in the world whenever a plugin runs for a player. With about 2,300 mobs, that took 27 ms per tick. It made the server late, and Calcite skips plugin tasks and messages in late ticks.

Set `radius = 256` for a 256-chunk range and reconnect so DH receives the new settings. Watch `/profile plugins` for budget overruns and `/tps` for slow ticks. A larger radius can grow the world on disk even while the player stands still.

- One section spans 16 chunks. Ridgeline needs region access to all of them. Cancellation stops queued work and further packets. Existing tickets expire on the server.
- Ridgeline holds up to 80 incoming requests until Calcite delivers them to the player queue. It retries the handoff every nine ticks for up to 600 ticks and ignores late duplicates.
- Each region instance queues up to 80 jobs. It requests the chunks of waiting sections while it builds the current one, and builds the oldest section whose chunks are ready. When tickets run out, the oldest section gets the next free ones. If Calcite skips a scheduled callback, Ridgeline resumes at the last completed step. If a callback stops mid-write, Ridgeline rebuilds the section. Recovery works with anti-xray on and flight prefetch off. A section fails after 600 ticks without a new chunk, not counting time without free tickets. Calcite builds before #1544 (22 December 2026) can leave a chunk unfinished, and sections at the edge of the generated world then fail this way. The memory cache holds up to 128 sections in 16 MiB and clears on restart. Timestamp checks also use the persistent cache. For a current client, Ridgeline sends a nine-byte DH reply without the terrain.
- While sections wait, Ridgeline keeps one small file read going in each world. Calcite delivers the result even in late ticks, so building continues when the server is behind. The same per-tick limit applies. At most 12 waiting sections check their chunks in one tick. With plugin API 1.8 or newer, a player crossing a block edge can also start this. On older servers, or when nobody in the world moves, the first section waits for a tick that starts on time.
- Ridgeline tracks up to 32 recipients for each of the last 128 distinct sections, even after the terrain bytes leave the cache. It refreshes nearby recipients when Calcite reports a break, placement, piston move, falling block landing or explosion. Event data must fit in 64 KiB and 4,095 NBT tags. Changes without an event, including command edits, can leave disk files stale.
- A chunk snapshot must fit below 4 MiB and within 65,535 NBT tags. A section can contain 4,096 material and biome pairs and 512 runs per column. Ridgeline sends up to 512 KiB per transfer per callback and 2 MiB per region per tick. It rejects sections above 8 MiB.
- Missing light arrays use zero block light and carry skylight down from above. Without a saved skylight layer above the terrain, the initial value is zero in the Nether and End and 15 elsewhere. Ridgeline reads up to 128 active beacons per section. It combines stained glass and pane colors into one tint per beam. The snapshot must include the beacon's saved level.
- Dimension IDs can contain up to 150 bytes. DH level keys encode dots as uppercase `D` and slashes as uppercase `S`. Minecraft IDs use lowercase letters, so these keys are distinct. Custom dimensions with dots or slashes get a new client cache key after upgrading from 0.2.

## Prepare and reuse local terrain

Calcite can generate the area around a player in parallel. For a 256-chunk radius, round the player's block coordinates to multiples of 64 and set the center with `/pregen center X Z`. Run `/pregen shape square`, `/pregen radius 4096` and `/pregen start`. Wait for completion. This covers 262,144 chunks, including the corners of the request area.

Build the cache from a saved copy of that Overworld. The helper needs zlib, libzstd and a native Clang toolchain. Set `REGION` to the copy's `dimensions/minecraft/overworld/region` directory and `SERVER` to the Calcite server directory. Use a fresh destination for each build. The native helper compresses each of the eight DH arrays as an independent Zstandard frame. A 256-chunk test area took about 1.4 GiB. Actual size depends on the terrain.

```sh
set -eu
make build/bake
files="$SERVER/plugins/ridgeline/files"
mkdir -p "$files"
stage=$(mktemp -d "$files/prepare.XXXXXXXX")
find "$REGION" -name 'r.*.mca' -print0 | xargs -0 -r -P 10 -n 1 build/bake "$stage"
if [ -d "$files/baked" ]; then mv "$files/baked" "$stage.previous"; fi
mv "$stage" "$files/baked"
```

For a local server, set `baked_overworld = 1` and `requests_per_second = 64`. Set `generationRequestRateLimit = 64` in the DH client config. Restart Calcite and the client. DH still requests new terrain out to `radius`. This mode limits sync checks on reconnect to 24 chunks and four requests per second at most so new terrain can load first.

Ridgeline reads both raw and Zstandard sections, up to four files per region per tick. It sends compressed sections directly to DH. It saves live samples uncompressed on a cache miss and removes affected files after observed block edits. Sections with active beacons or more than 1 MiB of data use live chunks. The disk cache persists across restarts and grows with exploration. Delete it with Calcite stopped to reclaim space. Clear or rebuild it after a world replacement, offline edit, or change that bypasses block events. The files identify a position, so a cache from another world can send the wrong terrain.

## Follow moving players

On a local Linux server with the default world path, build `build/bake` as above. Install Python 3 and `inotifywait` from inotify-tools. Start the helper alongside Calcite with `python3 flight.py "$SERVER"`. It reads saved Overworld region files and writes the plugin cache. Only Calcite generates chunks and saves the world.

Set `flight_prefetch = 1`, `generation = 1`, `baked_overworld = 1` and `anti_xray = 0` in the plugin config and restart Calcite.

For faster generation during flight, set `plugin-terrain-tickets=512` and `plugin-terrain-ready-ticks=4` in `calcite.properties`. The second setting releases tickets sooner once a chunk is ready. Both affect every plugin that reads terrain.

Ridgeline reports up to 32 Overworld players every four ticks while active. The helper prioritizes outstanding client requests, fills gaps within 32 chunks and favors the direction of travel farther out. Eight workers encode saved sections. The helper uses Zstandard level 12 during play and level 17 for offline region builds. The plugin checks the current radius again before requesting up to 64 chunks per tick. Ordinary requests still work if the helper stops or a chunk is still in memory.

All Overworld players can trigger generation, including players without DH. The cache and world grow as players explore. The helper stops requesting new terrain below 12 GiB free on the cache drive. This leaves ordinary player requests enabled. Stop the helper before rebuilding the cache or replacing the world.

## Verify

Run `make test` with Node.js. Use `make test-bake` with Python 3 and a Node.js release with Zstandard support to compare the native Anvil reader with the WASM encoder. The test drives the compiled WASM through a simulated Calcite host and writes packet fixtures to `build/`.

To check the fixtures with DH's own decoder, use Java 25. Set `DH_JAR` to the 3.4.1 mod jar and `LIBRARIES` to your launcher's Minecraft libraries directory.

```sh
deps=$(find "$LIBRARIES" -name '*.jar' | paste -sd:)
java -ea -cp "$DH_JAR:$deps" Verify.java
```

The check decodes session settings, level initialization, terrain transfers, updates and beacon payloads. It checks all 4,096 columns and the checksum with DH's unit-test data source, including a 4.6 MiB section with 384 runs per column. That path skips Minecraft's biome and block registry lookup. A live client is still needed to check rendering and network delivery.
