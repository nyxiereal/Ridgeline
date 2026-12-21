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

Calcite creates `plugins/ridgeline/config.toml` on first load. Restart after editing. Use decimal integers. If you upgrade from 0.2, set `slices_per_tick = 24` in your existing file to use the new default.

| Key | Default | Range | Purpose |
| --- | --- | --- | --- |
| `radius` | 64 | 4 to 512 | Maximum distance in chunks along either axis to a section center |
| `requests_per_second` | 2 | 1 to 20 | Per-player request limit per 20 ticks, counted separately for generation and sync. Also caps outstanding requests per player |
| `cache_seconds` | 120 | 1 to 3600 | Lifetime of a cached section |
| `generation` | 1 | 0 or 1 | Set to 0 to serve only loaded or cached terrain |
| `updates` | 1 | 0 or 1 | Send updates after observed block changes |
| `slices_per_tick` | 24 | 1 to 24 | Maximum number of 16-block-high slices per sampling tick. Complex slices use more of the tick budget |
| `anti_xray` | 0 | 0 or 1 | Set to 1 to send only the top of each column and omit beacon data |

The manifest requests `world_write` for terrain tickets and `events` for updates. Calcite grants both on request. Ridgeline never edits blocks.

## Performance and limits

A live Fabric client saved terrain beyond the server view distance in the Overworld, Nether and End with Calcite's default 10 ms deadline. Overworld sections took 2 to 5 seconds in that run. In a separate Wasmtime test that repeated the same loaded chunk 16 times, the first response moved from tick 136 to tick 42. Generation, queue depth and terrain complexity affect delivery time.

- Calcite allows 16 terrain tickets server-wide. Each expires after 100 ticks. One section spans 16 chunks. Ridgeline needs region access to all of them. Cancellation stops queued work and further packets. Existing tickets expire on the server.
- Each region instance builds one section at a time and queues up to 16 jobs. An active build times out after 600 ticks. The cache holds up to 128 sections in 16 MiB and clears on restart. After eviction, a timestamp sync can resend unchanged terrain.
- Ridgeline tracks up to 32 recipients for each of the last 128 distinct sections, even after the terrain bytes leave the cache. It refreshes nearby recipients when Calcite reports a break, placement, piston move, falling block landing or explosion. Event data must fit in 64 KiB and 4,095 NBT tags. Changes without an event, including command edits, can remain stale until a later request.
- A chunk snapshot must fit below 4 MiB and within 65,535 NBT tags. A section can contain 4,096 material and biome pairs and 512 runs per column. Ridgeline sends up to 512 KiB per transfer per callback and rejects sections above 8 MiB.
- Missing light arrays use zero block light and carry skylight down from above. Without a saved skylight layer above the terrain, the initial value is zero in the Nether and End and 15 elsewhere. Ridgeline reads up to 128 active beacons per section. It combines stained glass and pane colors into one tint per beam. The snapshot must include the beacon's saved level.
- Dimension IDs can contain up to 150 bytes. DH level keys encode dots as uppercase `D` and slashes as uppercase `S`. Minecraft IDs use lowercase letters, so these keys are distinct. Custom dimensions with dots or slashes get a new client cache key after upgrading from 0.2.

## Verify

Run `make test` with Node.js. The test drives the compiled WASM through a simulated Calcite host and writes packet fixtures to `build/`.

To check the fixtures with DH's own decoder, use Java 25. Set `DH_JAR` to the 3.4.1 mod jar and `LIBRARIES` to your launcher's Minecraft libraries directory.

```sh
deps=$(find "$LIBRARIES" -name '*.jar' | paste -sd:)
java -ea -cp "$DH_JAR:$deps" Verify.java
```

The check decodes session settings, level initialization, terrain transfers, updates and beacon payloads. It checks all 4,096 columns and the checksum with DH's unit-test data source, including a 4.6 MiB section with 384 runs per column. That path skips Minecraft's biome and block registry lookup. A live client is still needed to check rendering and network delivery.
