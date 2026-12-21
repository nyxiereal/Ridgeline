<img src="icon.png" alt="Ridgeline mountain" width="128">

# Ridgeline

Ridgeline is a server plugin for Calcite 26.4.1. It sends low-detail terrain to Distant Horizons 3.4.1 clients over `distant_horizons:msg`, protocol 17. Players without the mod can join as usual.

## What players see

Ridgeline serves the Overworld terrain that Calcite already has loaded. A player with a short client render distance can see terrain farther away if the server has those chunks loaded. Other players can also keep distant chunks loaded. A pregenerated world on disk alone won't extend the view.

For each 64×64 section, Ridgeline samples the surface height and top block at the center of each 4×4 square. It fills the square with that block down to Y -64. It uses default block properties, plains tint and full skylight. Expect coarse slopes and solid silhouettes beneath bridges and trees. It omits caves, block light and beacon beams.

The plugin advertises two requests per second per client and a 64-chunk range. It processes one section per region instance per tick. Requests beyond that budget, outside the range, in another dimension or missing any of the 16 full chunks receive an empty response. It doesn't refresh cached sections or synchronize edits.

Calcite API 1.5 exposes loaded heightmaps and blocks through `terrain_top_y` and `terrain_block_get`. Its `terrain_request` needs world write access and can load new terrain. There is no read-only ticket for existing chunks on disk. Ridgeline never requests a ticket.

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

## Verify

Run `make test` with Node.js. The test drives the compiled WASM through a simulated Calcite host and writes packet fixtures to `build/`.

To check the fixtures with DH's own decoder, use Java 25. Set `DH_JAR` to the 3.4.1 mod jar and `LIBRARIES` to your launcher's Minecraft libraries directory.

```sh
deps=$(find "$LIBRARIES" -name '*.jar' | paste -sd:)
java -ea -cp "$DH_JAR:$deps" Verify.java
```

The check decodes the session, level, split message and response payload. It checks all 4,096 columns and the checksum with DH's unit-test data source. That path skips Minecraft's biome and block registry lookup. A live client is still needed to check rendering and network delivery.
