<img src="icon.png" alt="Ridgeline mountain" width="128">

# Ridgeline

Ridgeline is a server plugin for Calcite 26.4.1. It sends low-detail terrain to Distant Horizons 3.4.1 clients over `distant_horizons:msg`, protocol 17. Players without the mod can join as usual.

## What players see

Ridgeline serves terrain beyond the server view distance. It requests missing chunks from Calcite and reads the resulting Anvil snapshots in the player's dimension. Each 64×64 section preserves all 4,096 columns, including caves, block properties, per-block biomes and available sky and block light. The plugin sends the result in pieces of up to 128 KiB. DH builds coarser levels on the client.

**Generation is on by default.** Exploring new areas can grow the world on disk. Full terrain also reveals underground blocks, including ores. The plugin reads snapshots directly, so packet-level anti-xray filters do not conceal them.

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

Calcite creates `plugins/ridgeline/config.toml` on first load. Restart after editing. Use decimal integers.

| Key | Default | Range | Purpose |
| --- | --- | --- | --- |
| `radius` | 64 | 4 to 512 | Maximum distance in chunks along either axis to a section center |
| `requests_per_second` | 2 | 1 to 20 | Per-player request limit per 20 ticks, counted separately for generation and sync. Also caps outstanding requests per player |
| `cache_seconds` | 120 | 1 to 3600 | Lifetime of a cached section |
| `generation` | 1 | 0 or 1 | Set to 0 to serve only loaded or cached terrain |
| `updates` | 1 | 0 or 1 | Send updates after observed block changes |
| `slices_per_tick` | 4 | 1 to 8 | Number of 16-block-high slices processed per sampling tick |

The manifest requests `world_write` for terrain tickets and `events` for updates. Calcite grants both on request. Ridgeline never edits blocks.

## Limits

- Calcite allows 16 terrain tickets server-wide, each lasting 100 ticks. One section spans 16 chunks. Generation can take longer when other plugins hold tickets. Cancellation stops queued work. Existing tickets expire on the server.
- Each region instance builds one section at a time, queues up to 16 jobs and caches eight sections in memory. An active job times out after 600 ticks. The cache disappears on restart. After eviction, a timestamp sync can resend an unchanged section.
- Break, place, piston and falling-block events invalidate the affected cached section. Up to eight recent recipients can receive a refresh. Changes outside these events, including commands and distant piston effects, can remain stale until a later request. Updates use the same queue and distance limits.
- A snapshot must fit below 1 MiB and within 16,383 NBT tags. A section can contain 4,096 material and biome pairs and 192 runs per column. Ridgeline rejects encoded sections over 1,047,987 bytes. The plugin needs region access to all 16 chunks.
- Missing light arrays use zero block light and carry skylight down from above. The initial skylight is zero in the Nether and End and 15 elsewhere. Active beacons with saved levels send white beams, up to 128 per section. Stained glass tint is unavailable.
- The plugin accepts dimension IDs up to 150 bytes. DH level keys replace dots and slashes with underscores. Avoid dimensions whose keys collide. Live testing covered the Overworld. The automated test also exercises Nether and End requests.

## Verify

Run `make test` with Node.js. The test drives the compiled WASM through a simulated Calcite host and writes packet fixtures to `build/`.

To check the fixtures with DH's own decoder, use Java 25. Set `DH_JAR` to the 3.4.1 mod jar and `LIBRARIES` to your launcher's Minecraft libraries directory.

```sh
deps=$(find "$LIBRARIES" -name '*.jar' | paste -sd:)
java -ea -cp "$DH_JAR:$deps" Verify.java
```

The check decodes session settings, level initialization, terrain transfers, updates and beacon payloads. It checks all 4,096 columns and the checksum with DH's unit-test data source. That path skips Minecraft's biome and block registry lookup. A live client is still needed to check rendering and network delivery.
